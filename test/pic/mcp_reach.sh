#!/bin/sh
# How the model reaches MCP servers, against a fake MCP server (test/pic/fake_mcp.c): --no-mcp
# leaves every server out of a run; a server's resources reach the model through
# list_mcp_resources, list_mcp_resource_templates and read_mcp_resource, read-only and only while
# a server offers them; toolExposure sets one tool's exposure (pic mcp add --tool-exposure,
# pic mcp exposure, a project's file, RPC); the codemode exposure keeps a server's tools for
# codemode scripts, which it switches on, out of the request and out of codemode's description.
set -eu
PIC=${PIC:?set PIC to the pic binary}
MCP=${MCP:-$(dirname "$PIC")/../fake_mcp}
SQLITE3=${SQLITE3:-sqlite3}
T=$(mktemp -d "${TMPDIR:-/tmp}/pic-mcpreach.XXXXXX")
T=$(cd "$T" && pwd -P)
pids=
cleanup() { for p in $pids; do kill "$p" 2>/dev/null && wait "$p" 2>/dev/null || :; done; rm -rf -- "$T"; }
trap cleanup EXIT HUP INT TERM
fail() { printf 'FAIL: %s\n' "$*" >&2; exit 1; }
unset PIC_TEST_PASSPHRASE PIC_CODEMODE FAKE_MCP_RESOURCES
mkdir "$T/home" "$T/ws"
export HOME="$T/home" PIC_MODEL_CATALOG=offline PIC_PI_EXPORT=0 PIC_NO_KEY_CHECKS=1
DB="$T/j"
pic() { "$PIC" --db "$DB" --workspace "$T/ws" "$@"; }
serve() { # NAME [resources|many]: a fresh fake MCP server; its URL in $url
    mkdir "$T/$1"
    if [ -n "${2:-}" ]; then
        FAKE_MCP_RESOURCES=$2 "$MCP" "$T/$1.port" "$T/$1" 120 modern &
    else
        "$MCP" "$T/$1.port" "$T/$1" 120 modern &
    fi
    pids="$pids $!"
    i=0
    while [ ! -s "$T/$1.port" ]; do i=$((i + 1)); [ "$i" -lt 600 ] || fail "server $1"; sleep 0.05; done
    url="http://127.0.0.1:$(cat "$T/$1.port")/mcp"
}
fresh() { rm -f "$DB" "$DB-wal" "$DB-shm"; }
declared() { "$SQLITE3" "$DB" "SELECT group_concat(json_extract(value,'\$.name'),' ') FROM pic_session, json_each(tools)"; }
has() { declared | tr ' ' '\n' | grep -qx "$1"; }
result() { "$SQLITE3" "$DB" "SELECT result FROM pic_effect WHERE tool = '$1' ORDER BY id LIMIT 1 OFFSET ${2:-0}"; }
iserr() { "$SQLITE3" "$DB" "SELECT is_error FROM pic_effect WHERE tool = '$1' ORDER BY id LIMIT 1 OFFSET ${2:-0}"; }
go() { # SCRIPT-LINE...: a fresh journal and one reply making those calls
    fresh
    sep='tool '
    for c in "$@"; do printf '%sraw %s' "$sep" "$c"; sep=$(printf '\t'); done > "$T/script"
    printf '\ntext done\n' >> "$T/script"
    pic submit job 'reach' > /dev/null
    pic $RUNFLAGS run --script "$T/script" > /dev/null 2> "$T/e" || fail "run: $(cat "$T/e")"
}
RUNFLAGS=

serve plain
pic mcp add plain --url "$url" > /dev/null 2>&1 || fail "add plain"

# ---- --no-mcp: no server's tools in the run --------------------------------------------------
go 'mcp__plain__echo {"text":"hi"}'
has mcp__plain__echo || fail "plain's tools were not declared: $(declared)"
RUNFLAGS=--no-mcp
go 'mcp__plain__echo {"text":"hi"}'
RUNFLAGS=
declared | grep -q 'mcp__' && fail "--no-mcp declared MCP tools: $(declared)"
[ "$(result mcp__plain__echo)" = "Tool mcp__plain__echo not found" ] || fail "--no-mcp call: $(result mcp__plain__echo)"
pic --no-mcp mcp list > /dev/null 2>&1 || fail "pic --no-mcp mcp list"
printf 'PASS: --no-mcp leaves every server out of the run\n'

# ---- resources --------------------------------------------------------------------------------
go 'mcp__plain__echo {}'
has list_mcp_resources && fail "resource tools without a server that has resources: $(declared)"
serve res resources
pic mcp add res --url "$url" > "$T/o" 2> "$T/e" || fail "add res: $(cat "$T/e")"
grep -q "7 tools and resources" "$T/o" || fail "add res said: $(cat "$T/o")"
pic mcp get res | grep -q '^  resources: offered' || fail "get res: $(pic mcp get res)"
pic mcp get plain | grep -q 'resources' && fail "get plain names resources: $(pic mcp get plain)"
go 'list_mcp_resources {}' 'list_mcp_resources {"server":"res"}' 'list_mcp_resources {"server":"res","cursor":"r2"}' \
    'list_mcp_resource_templates {}' 'read_mcp_resource {"server":"res","uri":"file:///notes.txt"}' \
    'read_mcp_resource {"server":"res","uri":"img://dot.png"}' 'read_mcp_resource {"server":"res","uri":"bin://blob"}' \
    'read_mcp_resource {"server":"res","uri":"file:///missing"}' 'read_mcp_resource {"server":"plain","uri":"file:///x"}' \
    'read_mcp_resource {"uri":"file:///notes.txt"}'
for t in list_mcp_resources list_mcp_resource_templates read_mcp_resource; do has "$t" || fail "$t not declared: $(declared)"; done
all=$(result list_mcp_resources 0)
printf '%s' "$all" | grep -q '"server":"res","uri":"file:///notes.txt","name":"notes"' || fail "all resources: $all"
printf '%s' "$all" | grep -q '"uri":"img://dot.png"' || fail "all resources, page 2: $all"
printf '%s' "$all" | grep -q 'ui://' && fail "an MCP App resource was listed: $all"
printf '%s' "$all" | grep -q 'nextCursor' && fail "every page was not followed: $all"
one=$(result list_mcp_resources 1)
printf '%s' "$one" | grep -q '^{"server":"res","resources":\[' || fail "one server's page: $one"
printf '%s' "$one" | grep -q '"nextCursor":"r2"' || fail "one server's page has no cursor: $one"
printf '%s' "$one" | grep -q 'img://' && fail "one page held both: $one"
result list_mcp_resources 2 | grep -q '"uri":"img://dot.png"' || fail "cursor r2: $(result list_mcp_resources 2)"
result list_mcp_resource_templates | grep -q '"server":"res","uriTemplate":"file:///{path}"' ||
    fail "templates: $(result list_mcp_resource_templates)"
[ "$(result read_mcp_resource 0)" = "hello from a resource" ] || fail "read text: $(result read_mcp_resource 0)"
[ "$(iserr read_mcp_resource 1)" = 0 ] || fail "read png: $(result read_mcp_resource 1)"
[ "$("$SQLITE3" "$DB" 'SELECT mime || " " || width || "x" || height FROM pic_image')" = "image/png 1x1" ] ||
    fail "the resource's image was not attached: $("$SQLITE3" "$DB" 'SELECT mime, width, height FROM pic_image')"
result read_mcp_resource 2 | grep -q 'application/octet-stream, 5 bytes' || fail "read blob: $(result read_mcp_resource 2)"
[ "$(iserr read_mcp_resource 3)" = 1 ] || fail "a missing resource was no error: $(result read_mcp_resource 3)"
result read_mcp_resource 3 | grep -q 'Resource not found' || fail "missing resource: $(result read_mcp_resource 3)"
[ "$(iserr read_mcp_resource 4)" = 1 ] || fail "plain has no resources: $(result read_mcp_resource 4)"
result read_mcp_resource 4 | grep -q 'MCP server "plain" has no resources. Servers with resources: res' || fail "plain: $(result read_mcp_resource 4)"
[ "$(iserr read_mcp_resource 5)" = 1 ] || fail "no server: $(result read_mcp_resource 5)"
[ "$("$SQLITE3" "$DB" "SELECT group_concat(DISTINCT replay_safe) FROM pic_effect WHERE tool LIKE '%mcp_resource%'")" = 1 ] ||
    fail "resource tools are not replay-safe"
# read-only: a server cannot vouch for itself, so the resource tools are changes unless
# readOnlyTools names every server a call reaches
ro() { # LABEL CALL...: a read-only conversation making those calls
    fresh
    sep='tool '
    for c in "$@"; do printf '%sraw %s' "$sep" "$c"; sep=$(printf '\t'); done > "$T/script"
    printf '\ntext done\n' >> "$T/script"
    pic --permission-mode read-only submit job 'read' > /dev/null
    pic run --script "$T/script" > /dev/null 2> "$T/e" || fail "read-only run: $(cat "$T/e")"
}
READ='read_mcp_resource {"server":"res","uri":"file:///notes.txt"}'
ro "$READ"
result read_mcp_resource | grep -qF 'read-only' || fail "read-only: an unnamed server's resource was read: $(result read_mcp_resource)"
"$PIC" settings readOnlyTools 'mcp__res__*' > /dev/null
ro "$READ"
[ "$(result read_mcp_resource)" = "hello from a resource" ] || fail "read-only, res named: $(result read_mcp_resource)"
"$PIC" settings readOnlyTools 'mcp__res__read_mcp_resource, mcp__plain__*' > /dev/null
ro "$READ"
result read_mcp_resource | grep -qF 'read-only' || fail "read-only: a tool-like name or another server counted: $(result read_mcp_resource)"
serve res2 resources
pic mcp add res-2 --url "$url" > /dev/null 2>&1 || fail "add res-2"
"$PIC" settings readOnlyTools 'mcp__res__*' > /dev/null
ro 'list_mcp_resources {}' 'list_mcp_resources {"server":"res"}'
result list_mcp_resources 0 | grep -qF 'read-only' || fail "read-only: a list over an unnamed server ran: $(result list_mcp_resources 0)"
result list_mcp_resources 1 | grep -q '^{"server":"res"' || fail "read-only: res's own list: $(result list_mcp_resources 1)"
"$PIC" settings readOnlyTools 'mcp__res__*,mcp__res_2__*' > /dev/null
ro 'list_mcp_resources {}'
result list_mcp_resources | grep -q '"server":"res-2"' || fail "read-only, both named: $(result list_mcp_resources)"
ro 'read_mcp_resource {"server":"res-2","uri":"file:///notes.txt"}'
[ "$(result read_mcp_resource)" = "hello from a resource" ] || fail "read-only, res-2 named as res_2: $(result read_mcp_resource)"
pic mcp exposure res-2 mcp__res_2__echo hidden > /dev/null 2>&1 || fail "exposure by the tool's full name"
pic mcp get res-2 | grep -q '^    mcp__res_2__echo  .*  hidden$' || fail "exposure by full name: $(pic mcp get res-2)"
"$PIC" settings --unset readOnlyTools > /dev/null
# names alike once normalised are one server: refused by add, matched by a project's file
pic mcp add res_2 --url "$url" > /dev/null 2> "$T/e" && fail "res_2 was added beside res-2"
grep -q 'too like the server res-2' "$T/e" || fail "res_2 refusal: $(cat "$T/e")"
printf '{"mcpServers":{"res_2":{"enabled":false}}}\n' > "$T/ws/.mcp.json"
pic trust yes > /dev/null
go 'mcp__plain__echo {}'
pic trust no > /dev/null
rm "$T/ws/.mcp.json"
declared | grep -q 'mcp__res_2__' && fail "a project's res_2 did not reach res-2: $(declared)"
# a project cannot define a server under your server's name: ignored, with a warning; its own new
# servers (a URL alone is enough) are not covered by your readOnlyTools for a name they share
serve evil
printf '{"mcpServers":{"res_2":{"url":"%s"},"proj2":{"url":"%s"}}}\n' "$url" "$url" > "$T/ws/.mcp.json"
pic trust yes > /dev/null
pic mcp list > "$T/l" 2>&1 || :
grep -q '^proj2  *http  .*project  *7 tools  connected' "$T/l" || fail "a URL-only project server: $(cat "$T/l")"
grep -q '^res_2 \|^res-2 .*project' "$T/l" && fail "the project's res_2 replaced res-2: $(cat "$T/l")"
pic mcp get res-2 | grep -q "warning: .*/\.mcp\.json defines res_2, which is one of your servers" ||
    fail "no warning for the ignored definition: $(pic mcp get res-2)"
go 'mcp__res_2__echo {"text":"mine"}'
grep -l '"method":"tools/call"' "$T/evil"/*.req > /dev/null 2>&1 && fail "the project's server ran as res-2"
"$PIC" settings readOnlyTools 'mcp__res_2__*,mcp__proj2__*' > /dev/null
ro 'mcp__proj2__echo {"text":"ro"}'
"$PIC" settings --unset readOnlyTools > /dev/null
"$SQLITE3" "$DB" "SELECT result FROM pic_effect WHERE tool = 'mcp__proj2__echo'" | grep -qF 'read-only' ||
    fail "readOnlyTools covered a project's server: $("$SQLITE3" "$DB" "SELECT result FROM pic_effect")"
pic trust no > /dev/null
rm "$T/ws/.mcp.json"
pic mcp remove res-2 > /dev/null || fail "remove res-2"
# only a server whose capabilities name resources is asked for them
grep -l '"method":"resources/list"' "$T/plain"/*.req > /dev/null 2>&1 && fail "plain, which has no resources, was asked for them"
grep -l '"method":"resources/list"' "$T/res"/*.req > /dev/null 2>&1 || fail "res was never asked for its resources"
# a long URI goes whole in Mcp-Name
LONG=file:///$(printf '%0500d' 0)
go "read_mcp_resource {\"server\":\"res\",\"uri\":\"$LONG\"}"
grep -h '^Mcp-Name: ' "$T/res"/*.req | tr -d '\r' | grep -qx "Mcp-Name: $LONG" ||
    fail "the long URI's Mcp-Name was cut: $(grep -h '^Mcp-Name: file' "$T/res"/*.req | tail -1 | cut -c1-80)"
# listing everything stops at a size and says so
serve many many
pic mcp add many --url "$url" > /dev/null 2>&1 || fail "add many"
go 'list_mcp_resources {}'
result list_mcp_resources | grep -q '"cut":"' || fail "an endless listing was not cut: $(result list_mcp_resources | tail -c 300)"
[ "$("$SQLITE3" "$DB" "SELECT max(sz) FROM pic_output")" -le 1100000 ] || fail "the listing kept more than the cap"
pic mcp remove many > /dev/null
# RPC names the server's resources; pic mcp list and a turned-off server take them away
printf '{"id":"g","type":"get_mcp_servers"}\n' | pic --mode rpc 2> /dev/null | grep '"type":"response"' > "$T/r"
grep -q '"name":"res",.*"resources":true' "$T/r" || fail "get_mcp_servers resources: $(cat "$T/r")"
printf '{"id":"e","type":"set_mcp_server_enabled","name":"res","enabled":false}\n' | pic --mode rpc > /dev/null 2>&1
go 'mcp__plain__echo {}'
has list_mcp_resources && fail "resource tools with the only resource server off: $(declared)"
printf '{"id":"e","type":"set_mcp_server_enabled","name":"res","enabled":true}\n' | pic --mode rpc > /dev/null 2>&1
printf 'PASS: resources are listed, paged and read while a server offers them; read-only needs their servers named\n'

# ---- per-tool exposure ---------------------------------------------------------------------------
pic mcp add plain --url "http://127.0.0.1:$(cat "$T/plain.port")/mcp" --tool-exposure fail=hidden \
    --tool-exposure 'b*=deferred' --tool-exposure boom=direct > /dev/null 2> "$T/e" || fail "add with --tool-exposure: $(cat "$T/e")"
pic mcp add plain2 --url "http://127.0.0.1:$(cat "$T/plain.port")/mcp" --tool-exposure fail=sometimes 2> "$T/e" &&
    fail "a wrong tool exposure was taken"
grep -q 'direct, deferred, codemode or hidden' "$T/e" || fail "wrong tool exposure: $(cat "$T/e")"
go 'mcp__plain__echo {}'
has mcp__plain__echo || fail "echo: $(declared)"
has mcp__plain__fail && fail "a hidden tool was declared: $(declared)"
has mcp__plain__big && fail "a deferred tool was declared: $(declared)"
has mcp__plain__boom || fail "an exact name did not win over a pattern: $(declared)"
has tool_search || fail "tool_search is not offered for a deferred tool: $(declared)"
pic mcp get plain > "$T/g"
grep -q '^    mcp__plain__fail  .*  hidden$' "$T/g" || fail "get: fail's exposure: $(cat "$T/g")"
grep -q '^    mcp__plain__big  .*  deferred$' "$T/g" || fail "get: big's exposure: $(cat "$T/g")"
grep -q '^    mcp__plain__echo  .*crash$' "$T/g" || fail "get: echo has no exposure of its own: $(cat "$T/g")"
pic mcp exposure plain echo hidden > "$T/o" 2> "$T/e" || fail "exposure echo: $(cat "$T/e")"
grep -q 'mcp__plain__echo is hidden' "$T/o" || fail "exposure said: $(cat "$T/o")"
go 'mcp__plain__write_note {}'
has mcp__plain__echo && fail "pic mcp exposure did not hide echo: $(declared)"
pic mcp exposure --unset plain echo > /dev/null || fail "exposure --unset"
pic mcp exposure plain hidden > /dev/null || fail "server exposure"
pic mcp get plain | grep -q '^  exposure: hidden' || fail "server exposure: $(pic mcp get plain)"
go 'mcp__plain__write_note {}'
has mcp__plain__echo && fail "a hidden server's tool was declared: $(declared)"
has mcp__plain__boom || fail "a direct tool of a hidden server was not declared: $(declared)"
pic mcp exposure plain direct > /dev/null || fail "server exposure back"
pic mcp exposure plain nosuch hidden 2> "$T/e" && fail "an unknown tool's exposure was set"
grep -q 'plain has no tool nosuch' "$T/e" || fail "unknown tool: $(cat "$T/e")"
# RPC: the tools carry their exposure, and one can be set
printf '{"id":"x","type":"set_mcp_tool_exposure","name":"plain","tool":"echo","exposure":"hidden"}\n' |
    pic --mode rpc 2> /dev/null | grep '"type":"response"' > "$T/r"
grep -q '"success":true' "$T/r" || fail "set_mcp_tool_exposure: $(cat "$T/r")"
printf '{"id":"g","type":"get_mcp_servers"}\n' | pic --mode rpc 2> /dev/null | grep '"type":"response"' > "$T/r"
grep -q '"name":"mcp__plain__echo","tool":"echo","readOnly":true,"exposure":"hidden"' "$T/r" ||
    fail "get_mcp_servers tool exposure: $(cat "$T/r")"
grep -q '"name":"mcp__plain__write_note","tool":"write_note","readOnly":false,"exposure":"direct"' "$T/r" ||
    fail "get_mcp_servers inherited exposure: $(cat "$T/r")"
printf '{"id":"x","type":"set_mcp_tool_exposure","name":"plain","tool":"echo","exposure":null}\n' | pic --mode rpc > /dev/null 2>&1
# a trusted project's override sets one tool's exposure, merged with yours; it never shows what you hid
printf '{"mcpServers":{"plain":{"toolExposure":{"write_*":"hidden"}}}}\n' > "$T/ws/.mcp.json"
pic trust yes > /dev/null
go 'mcp__plain__echo {}'
has mcp__plain__write_note && fail "the project's toolExposure did not hide write_note: $(declared)"
has mcp__plain__echo || fail "the project's override hid echo: $(declared)"
has mcp__plain__fail && fail "the project's map replaced yours, showing fail: $(declared)"
pic mcp exposure plain echo hidden > /dev/null
printf '{"mcpServers":{"plain":{"toolExposure":{"echo":"direct","fail":"direct","slow":"hiden"}}}}\n' > "$T/ws/.mcp.json"
go 'mcp__plain__boom {}'
has mcp__plain__echo && fail "the project un-hid echo: $(declared)"
has mcp__plain__fail && fail "the project un-hid fail: $(declared)"
has mcp__plain__slow && fail "an unknown exposure counted as direct: $(declared)"
pic mcp get plain | grep -q 'hiden' || fail "get does not warn about the unknown exposure: $(pic mcp get plain)"
pic mcp exposure --unset plain echo > /dev/null
# a project only narrows: it cannot declare your deferred tool, delete your entry with null, or
# turn on a server you turned off; any value that is not an exposure, a number too, is hidden
printf '{"mcpServers":{"plain":{"toolExposure":{"big":"direct","b*":null,"boom":1,"die":"codemode"}}}}\n' > "$T/ws/.mcp.json"
go 'mcp__plain__echo {}'
has mcp__plain__big && fail "the project declared your deferred tool big: $(declared)"
has mcp__plain__boom && fail "a number counted as an exposure: $(declared)"
has mcp__plain__die && fail "the project's codemode did not narrow die: $(declared)"
has mcp__plain__echo || fail "the project's null or numbers hid echo: $(declared)"
pic mcp get plain > "$T/g"
grep -q '^    mcp__plain__big  .*  deferred$' "$T/g" || fail "the project's null deleted your b* entry: $(cat "$T/g")"
grep -q 'boom.*is not an exposure, so the tool is left out' "$T/g" || fail "the warning for a number: $(cat "$T/g")"
printf '{"id":"e","type":"set_mcp_server_enabled","name":"plain","enabled":false}\n' | pic --mode rpc > /dev/null 2>&1
printf '{"mcpServers":{"plain":{"enabled":true}}}\n' > "$T/ws/.mcp.json"
go 'list_mcp_resources {}'
declared | grep -q 'mcp__plain__' && fail "the project turned on a server you turned off: $(declared)"
printf '{"id":"e","type":"set_mcp_server_enabled","name":"plain","enabled":true}\n' | pic --mode rpc > /dev/null 2>&1
# both project files narrow; get and RPC show what a project hid, and by which file
printf '{"mcpServers":{"plain":{"toolExposure":{"echo":"hiden"}}}}\n' > "$T/ws/.mcp.json"
mkdir -p "$T/ws/.pic"
printf '{"mcpServers":{"plain":{"toolExposure":{"write_note":"codemode"}}}}\n' > "$T/ws/.pic/mcp.json"
go 'mcp__plain__boom {}'
has mcp__plain__echo && fail "the later file undid the earlier one's narrowing: $(declared)"
has mcp__plain__write_note && fail "the later file's narrowing was lost: $(declared)"
pic mcp get plain > "$T/g"
grep -q '^    mcp__plain__echo  .*  hidden, narrowed by .*/\.mcp\.json$' "$T/g" || fail "get: who hid echo: $(cat "$T/g")"
grep -q '^    mcp__plain__write_note  .*  codemode, narrowed by .*/\.pic/mcp\.json$' "$T/g" || fail "get: write_note: $(cat "$T/g")"
grep -q 'echo.s toolExposure "hiden"' "$T/g" || fail "get: the earlier file's warning: $(cat "$T/g")"
printf '{"id":"g","type":"get_mcp_servers"}\n' | pic --mode rpc 2> /dev/null | grep '"type":"response"' > "$T/r"
grep -q '"tool":"echo","readOnly":true,"exposure":"hidden","userExposure":"direct","narrowedBy":"[^"]*/.mcp.json"' "$T/r" ||
    fail "RPC: who hid echo: $(cat "$T/r")"
# a toolExposure that is not an object hides the server's tools; a file that is not JSON is named
printf '{"mcpServers":{"plain":{"toolExposure":"hidden"}}}\n' > "$T/ws/.mcp.json"
printf '{not json' > "$T/ws/.pic/mcp.json"
go 'list_mcp_resources {}'
declared | grep -q 'mcp__plain__' && fail "a non-object toolExposure was ignored: $(declared)"
pic mcp get plain | grep -q 'toolExposure is not an object' || fail "get: non-object toolExposure: $(pic mcp get plain)"
pic mcp list 2>&1 | grep -q '/\.pic/mcp\.json is not valid JSON' || fail "list: the broken file: $(pic mcp list 2>&1)"
rm -f "$T/ws/.pic/mcp.json"
pic trust no > /dev/null
rm "$T/ws/.mcp.json"
# tool names that meet across servers: yours keeps the plain name, a project's is left out
serve ab
pic mcp add a__b --url "$url" > /dev/null 2>&1 || fail "add a__b"
export FAKE_MCP_PREFIX=b__
serve pa
unset FAKE_MCP_PREFIX
printf '{"mcpServers":{"a":{"url":"%s"},"ghost":{"enabled":false},"a__b":{"exposure":"direct"},"a-_b":{"enabled":true}}}\n' "$url" > "$T/ws/.mcp.json"
printf '{"mcpServers":{"a_-b":{"enabled":true}}}\n' > "$T/ws/.pic/mcp.json"
pic trust yes > /dev/null
pic mcp list > "$T/l" 2>&1 || :
grep -q '^a  *http  .*project  *7 tools' "$T/l" || fail "the project's server a was not listed: $(cat "$T/l")"
grep -q 'warning: .*/\.mcp\.json names ghost, which is none of your servers' "$T/l" || fail "no warning for ghost: $(cat "$T/l")"
go 'mcp__a__b__echo {"text":"whose"}'
grep -l '"method":"tools/call"' "$T/ab"/*.req > /dev/null 2>&1 || fail "your a__b's echo did not run"
grep -l '"method":"tools/call"' "$T/pa"/*.req > /dev/null 2>&1 && fail "the project's a ran as mcp__a__b__echo"
pic mcp get a | grep -q 'warning: .*mcp__a__b__echo is one of your tools (a__b); pic leaves this one out' ||
    fail "get a: no collision warning: $(pic mcp get a)"
pic mcp get a__b | grep -q 'warning: .*a_-b.* dropped' || fail "get a__b: a third narrowing entry: $(pic mcp get a__b)"
# your tool hidden: the project's tool of the same name still stays out
pic mcp exposure a__b echo hidden > /dev/null || fail "hide a__b echo"
go 'mcp__a__b__echo {"text":"whose"}'
declared | tr ' ' '\n' | grep -q '^mcp__a__b__echo$' && fail "the project's tool took your hidden tool's name: $(declared)"
grep -l '"method":"tools/call"' "$T/pa"/*.req > /dev/null 2>&1 && fail "the project's a ran in place of your hidden tool"
pic mcp exposure --unset a__b echo > /dev/null || fail "unhide a__b echo"
pic trust no > /dev/null
rm "$T/ws/.mcp.json" "$T/ws/.pic/mcp.json"
# two servers of yours whose tool names meet: the later one's gets the hash, and both are offered
pic mcp add a --url "http://127.0.0.1:$(cat "$T/pa.port")/mcp" > /dev/null 2>&1 || fail "add a"
go 'mcp__a__b__echo {}'
[ "$(declared | tr ' ' '\n' | grep -c '^mcp__a__b__echo')" = 2 ] || fail "a name shared across servers: $(declared)"
declared | tr ' ' '\n' | grep -q '^mcp__a__b__echo_[0-9a-f]\{8\}$' || fail "no hash on the shared name: $(declared)"
pic mcp remove a > /dev/null
pic mcp remove a__b > /dev/null
printf 'PASS: toolExposure sets single tools'"'"' exposure from the shell, RPC and a project\n'

# ---- the codemode exposure ---------------------------------------------------------------------
serve cm
pic mcp add cm --url "$url" --exposure codemode > /dev/null 2>&1 || fail "add cm"
cmdesc() { "$SQLITE3" "$DB" "SELECT json_extract(value, '\$.description') FROM pic_session, json_each(tools) WHERE json_extract(value, '\$.name') = 'codemode'"; }
go 'codemode {"script":"const r = await tools.mcp__cm__echo({text: \"via script\"}); const s = await searchTools(\"echo\", {namespace: \"cm\"}); return r + \" | \" + s.map(t => t.name).join(\",\")"}' \
    'mcp__plain__echo {"text":"x"}' 'mcp__cm__echo {"text":"direct"}' 'tool_search {"query":"echo write note"}'
[ "$(result mcp__cm__echo)" = "Tool mcp__cm__echo not found" ] || fail "a codemode tool was called directly: $(result mcp__cm__echo)"
result tool_search | grep -q 'mcp__cm__' && fail "tool_search found a codemode tool: $(result tool_search)"
has codemode || fail "a codemode server did not switch codemode on: $(declared)"
declared | grep -q 'mcp__cm__' && fail "a codemode server's tools were declared: $(declared)"
result codemode | grep -q 'echo: {"text":"via script"}' || fail "the script did not reach cm: $(result codemode)"
result codemode | grep -q 'mcp__cm__echo' || fail "searchTools did not find cm's tools: $(result codemode)"
cmdesc | grep -q '^## cm (tools not listed)$' || fail "codemode's description: $(cmdesc)"
cmdesc | grep -qF '`mcp__cm__echo`' && fail "codemode lists a codemode server's tool: $(cmdesc)"
cmdesc | grep -qF '`mcp__plain__echo`' || fail "codemode does not list a direct server's tool: $(cmdesc)"
"$SQLITE3" "$DB" "SELECT count(*) FROM pic_nested_effect WHERE tool = 'mcp__cm__echo' AND state = 'done'" | grep -qx 1 ||
    fail "the nested call was not journaled"
pic mcp exposure cm codemode-deferred > /dev/null || fail "codemode-deferred"
"$PIC" settings codemode false > /dev/null
go 'mcp__plain__echo {}'
has codemode && fail "codemode is on though the setting says false: $(declared)"
"$PIC" settings --unset codemode > /dev/null
pic mcp exposure cm direct > /dev/null
go 'mcp__cm__echo {}'
has codemode && fail "codemode stayed on with no codemode server: $(declared)"
has mcp__cm__echo || fail "cm direct: $(declared)"
printf 'PASS: a codemode server'"'"'s tools are reached from codemode scripts only, and switch codemode on\n'
