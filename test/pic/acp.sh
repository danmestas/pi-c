#!/bin/sh
# Generic ACP harness registry and dual transport (stdio + remote HTTP+SSE via pic-acp-sidecar.py,
# TLS IP-SAN + --ca + HTTP Basic, RPC commands, and noos pic-inproc proof).
set -eu
PIC=${PIC:?set PIC to the pic binary}
ACP=${ACP:?set ACP to the fake_acp binary}
SQLITE3=${SQLITE3:-sqlite3}
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
SIDECAR="$ROOT/tools/pic-acp-sidecar.py"
FAULTS=yes
[ "${1:-}" = --no-faults ] && FAULTS=no
PY=${PIC_PYTHON:-}
[ -n "$PY" ] && [ -x "$PY" ] || PY=$(python3 -c 'import sys; print(sys.executable)' 2>/dev/null </dev/null || :)
[ -n "$PY" ] || [ ! -x /opt/homebrew/bin/python3 ] || PY=/opt/homebrew/bin/python3
[ -n "$PY" ] || [ ! -x /usr/bin/python3 ] || PY=/usr/bin/python3
T=$(mktemp -d "${TMPDIR:-/tmp}/pic-acp.XXXXXX")
T=$(cd "$T" && pwd -P)
spid1=
spid2=
stop_sidecars() {
    [ -n "$spid1" ] && kill "$spid1" 2>/dev/null && wait "$spid1" 2>/dev/null || :; spid1=
    [ -n "$spid2" ] && kill "$spid2" 2>/dev/null && wait "$spid2" 2>/dev/null || :; spid2=
}
cleanup() { stop_sidecars; rm -rf -- "$T"; }
trap cleanup EXIT HUP INT TERM
fail() { printf 'FAIL: %s\n' "$*" >&2; exit 1; }
unset PIC_TEST_PASSPHRASE SSL_CERT_FILE
mkdir -p "$T/home" "$T/ws"
export HOME="$T/home" PIC_MODEL_CATALOG=offline PIC_PI_EXPORT=0 PIC_NO_KEY_CHECKS=1
pic() { "$PIC" --db "$T/j" --workspace "$T/ws" "$@"; }

# 1. Input validation: names, URLs, flags, secret safety.
pic harnesses add 'BadName' -- "$ACP" 2> "$T/e1" && fail "uppercase harness name accepted"
pic harnesses add 'a/b' -- "$ACP" 2> /dev/null && fail "slash harness name accepted"
pic harnesses add local -- 2> /dev/null && fail "empty stdio command accepted"
pic harnesses add rem http://example.com/v1/acp 2> "$T/e2" && fail "non-loopback http URL accepted"
grep -q 'only to this machine' "$T/e2" || fail "http check: $(cat "$T/e2")"
pic harnesses add rem 'https://u:p@example.com/v1/acp' 2> /dev/null && fail "URL with userinfo accepted"
pic harnesses add rem http://127.0.0.1:1/v1/acp --key sk-leaked-acp 2> "$T/e3" && fail "--key VALUE accepted"
grep -q -- '--key takes no value' "$T/e3" || fail "--key inline err: $(cat "$T/e3")"
grep -q 'sk-leaked-acp' "$T/e3" && fail "--key echoed secret"
pic harnesses add rem http://127.0.0.1:1/v1/acp --key --basic 2> /dev/null && fail "--key --basic accepted"
pic harnesses add rem http://127.0.0.1:1/v1/acp --ca "$T/missing.pem" 2> /dev/null && fail "missing --ca accepted"
pic harnesses list | grep -q 'No saved ACP harnesses' || fail "rejected adds saved a row: $(pic harnesses list)"
printf 'PASS: harness names, URLs, --ca and auth flags are validated without echoing secrets\n'

# 2. Local stdio harness lifecycle: add, list, list --json, test, dirty-meta sanitize, remove.
pic harnesses add local -- "$ACP" > "$T/add.out" 2> "$T/add.err" || fail "add stdio: $(cat "$T/add.err")"
grep -q 'Saved the ACP harness local (stdio:' "$T/add.out" || fail "add stdio msg: $(cat "$T/add.out")"
pic harnesses list | grep -q '^local .*stdio' || fail "list stdio: $(pic harnesses list)"
pic harnesses test local > "$T/t1.out" 2> "$T/t1.err" || fail "test stdio: $(cat "$T/t1.err")"
grep -q '^local: fake-acp 1\.2\.3 (ACP v1)$' "$T/t1.out" || fail "test stdio summary: $(cat "$T/t1.out")"
pic harnesses list --json > "$T/l1.json" || fail "list --json"
grep -q '"name":"local","kind":"stdio"' "$T/l1.json" || fail "list --json kind: $(cat "$T/l1.json")"
grep -q '"agentName":"fake-acp","agentVersion":"1.2.3"' "$T/l1.json" || fail "list --json meta: $(cat "$T/l1.json")"
grep -q '"embeddedContext":true' "$T/l1.json" || fail "list --json caps: $(cat "$T/l1.json")"

# Dirty ANSI escape metadata from untrusted agent is stripped.
FAKE_ACP_DIRTY_META=1 pic harnesses test local > "$T/tdirty.out" 2> "$T/tdirty.err" || fail "dirty test: $(cat "$T/tdirty.err")"
grep -q '^local: fake-acp 1\.2\.3 (ACP v1)$' "$T/tdirty.out" || fail "dirty summary: $(cat "$T/tdirty.out")"
if [ -n "$PY" ]; then
    "$PY" -c '
import sys
for p in sys.argv[1:]:
    b = open(p, "rb").read()
    assert b"\x1b" not in b, f"ESC leaked in {p}"
' "$T/tdirty.out" || fail "ANSI escape leaked from agentInfo"
fi
pic harnesses remove local > "$T/rm.out" || fail "remove stdio"
grep -q 'Removed the ACP harness local' "$T/rm.out" || fail "remove msg: $(cat "$T/rm.out")"
pic harnesses remove local 2> /dev/null && fail "removing twice succeeded"
printf 'PASS: local stdio harness add/list/test/sanitize/remove works end-to-end\n'

# 3. Remote HTTP+SSE sidecar with TLS IP-SAN + --ca + HTTP Basic auth.
if command -v openssl > /dev/null 2>&1 && [ -n "$PY" ] && [ -f "$SIDECAR" ]; then
    # Generate two private CAs and leaf cert with IP:127.0.0.1 SAN (LibreSSL & OpenSSL 3 compatible).
    for n in 1 2; do
        printf '[req]\ndistinguished_name=dn\nx509_extensions=v3\n[dn]\n[v3]\nbasicConstraints=critical,CA:TRUE\nkeyUsage=critical,keyCertSign,cRLSign\nsubjectKeyIdentifier=hash\nauthorityKeyIdentifier=keyid:always\n' > "$T/ca$n.cnf"
        openssl ecparam -name prime256v1 -genkey -noout -out "$T/ca$n.key" 2>/dev/null || fail "gen ca$n key"
        openssl req -new -x509 -sha256 -key "$T/ca$n.key" -days 2 -subj "/CN=pic-acp-ca-$n" \
            -config "$T/ca$n.cnf" -extensions v3 -out "$T/ca$n.pem" 2>/dev/null || fail "gen ca$n"
        openssl ecparam -name prime256v1 -genkey -noout -out "$T/srv$n.key" 2>/dev/null || fail "gen srv$n key"
        openssl req -new -sha256 -key "$T/srv$n.key" -subj "/CN=127.0.0.1" -out "$T/srv$n.csr" 2>/dev/null || fail "gen csr$n"
        printf 'basicConstraints=CA:FALSE\nsubjectAltName=IP:127.0.0.1\nauthorityKeyIdentifier=keyid\n' > "$T/ext$n.cnf"
        openssl x509 -req -sha256 -in "$T/srv$n.csr" -CA "$T/ca$n.pem" -CAkey "$T/ca$n.key" -CAcreateserial \
            -days 2 -extfile "$T/ext$n.cnf" -out "$T/srv$n.pem" 2>/dev/null || fail "sign srv$n"
        chmod 600 "$T/ca$n.key" "$T/srv$n.key"
        chmod 644 "$T/ca$n.pem" "$T/srv$n.pem"
    done

    # Sidecar 1: TLS (ca1) without auth (works in both dev and release --no-faults builds).
    "$PY" "$SIDECAR" --host 127.0.0.1 --port-file "$T/s1.port" --cmd "$ACP" \
        --cert "$T/srv1.pem" --key "$T/srv1.key" &
    spid1=$!

    # Sidecar 2: TLS (ca1) WITH HTTP Basic auth + secondary named route /v1/acp/other.
    ACP_PW="pic-acp-secret-$$"
    ACP_BASIC_CRED="alice:$ACP_PW" "$PY" "$SIDECAR" --host 127.0.0.1 --port-file "$T/s2.port" \
        --cmd "$ACP" --harness "other=$ACP" --auth-env ACP_BASIC_CRED --cert "$T/srv1.pem" --key "$T/srv1.key" &
    spid2=$!

    i=0
    while [ ! -s "$T/s1.port" ] || [ ! -s "$T/s2.port" ]; do
        i=$((i + 1)); [ "$i" -lt 600 ] || fail "sidecars did not start"; sleep 0.05
    done
    port1=$(cat "$T/s1.port")
    port2=$(cat "$T/s2.port")

    # Wrong CA pin rejected.
    pic harnesses add badpin "https://127.0.0.1:$port1/v1/acp" --ca "$T/ca2.pem" > /dev/null || fail "add badpin"
    pic harnesses test badpin > /dev/null 2> "$T/badpin.err" && fail "wrong CA pin succeeded"
    grep -q 'not signed by a trusted CA' "$T/badpin.err" || fail "wrong CA err: $(cat "$T/badpin.err")"
    pic harnesses remove badpin > /dev/null

    # Valid TLS IP-SAN + --ca pin succeeds.
    pic harnesses add tlsrem "https://127.0.0.1:$port1/v1/acp" --ca "$T/ca1.pem" > /dev/null || fail "add tlsrem"
    pic harnesses test tlsrem > "$T/tr.out" 2> "$T/tr.err" || fail "test tlsrem: $(cat "$T/tr.err")"
    grep -q '^tlsrem: fake-acp 1\.2\.3 (ACP v1)$' "$T/tr.out" || fail "tlsrem summary: $(cat "$T/tr.out")"

    if [ "$FAULTS" = yes ]; then
        # Authenticated HTTP Basic + TLS IP-SAN + --ca.
        printf 'alice\n%s\n' "$ACP_PW" | PIC_TEST_PASSPHRASE=pass pic harnesses add valet-acp \
            "https://127.0.0.1:$port2/v1/acp" --basic --ca "$T/ca1.pem" > "$T/va.out" 2> "$T/va.err" ||
            fail "add valet-acp --basic: $(cat "$T/va.err")"
        grep -q 'with its user and password, sealed' "$T/va.out" || fail "va msg: $(cat "$T/va.out")"
        pic keys | grep -q '_acp_' && fail "internal _acp_ credential leaked into pic keys: $(pic keys)"
        PIC_TEST_PASSPHRASE=pass pic harnesses test valet-acp > "$T/vat.out" 2> "$T/vat.err" ||
            fail "test valet-acp: $(cat "$T/vat.err")"
        grep -q '^valet-acp: fake-acp 1\.2\.3 (ACP v1)$' "$T/vat.out" || fail "vat summary: $(cat "$T/vat.out")"
        pic harnesses list | grep -q 'valet-acp .*user alice, password set' || fail "va list: $(pic harnesses list)"
        grep -c "$ACP_PW" "$T/va.out" "$T/va.err" "$T/vat.out" "$T/vat.err" | grep -qv ':0$' &&
            fail "Basic password leaked in CLI output"

        # URL change without new credential deletes the old sealed credential.
        pic harnesses add valet-acp "https://127.0.0.1:$port1/v1/acp" --ca "$T/ca1.pem" > /dev/null || fail "url change"
        n_cred=$("$SQLITE3" "$HOME/.pic/pic.sqlite" "SELECT count(*) FROM picu_credential WHERE name = '_acp_valet-acp'")
        [ "$n_cred" = 0 ] || fail "URL change left old sealed _acp_ credential behind"

        # Re-add with Basic, then remove deletes the sealed credential too.
        printf 'alice\n%s\n' "$ACP_PW" | PIC_TEST_PASSPHRASE=pass pic harnesses add valet-acp \
            "https://127.0.0.1:$port2/v1/acp" --basic --ca "$T/ca1.pem" > /dev/null || fail "re-add valet-acp"
        pic harnesses remove valet-acp > /dev/null || fail "remove valet-acp"
        n_cred=$("$SQLITE3" "$HOME/.pic/pic.sqlite" "SELECT count(*) FROM picu_credential WHERE name = '_acp_valet-acp'")
        [ "$n_cred" = 0 ] || fail "remove left sealed _acp_ credential behind"
        printf 'PASS: remote HTTP+SSE ACP over TLS IP-SAN + --ca + sealed HTTP Basic works end-to-end\n'
    else
        printf 'PASS: remote HTTP+SSE ACP over TLS IP-SAN + --ca works end-to-end\n'
    fi

    # 4. Sidecar hardening regressions: pretty-printed JSON body, unhashable id -> 400,
    #    cross-route session isolation, and --auth-env scrubbed from child environment.
    "$PY" - "$port2" "$T/ca1.pem" "alice:$ACP_PW" <<'PY' || fail "sidecar hardening regression failed"
import base64, json, ssl, sys, urllib.error, urllib.request

port, cafile, auth = int(sys.argv[1]), sys.argv[2], sys.argv[3]
ctx = ssl.create_default_context(cafile=cafile)
hdr_auth = "Basic " + base64.b64encode(auth.encode()).decode()

def req(method, path, body=None, sid=None):
    headers = {"Authorization": hdr_auth}
    if body is not None:
        headers["Content-Type"] = "application/json"
    if sid:
        headers["Acp-Session-Id"] = sid
    r = urllib.request.Request(f"https://127.0.0.1:{port}{path}", data=body, headers=headers, method=method)
    try:
        with urllib.request.urlopen(r, context=ctx, timeout=5) as resp:
            return resp.status, dict(resp.headers), resp.read().decode("utf-8", "replace")
    except urllib.error.HTTPError as e:
        return e.code, dict(e.headers), e.read().decode("utf-8", "replace")

# Pretty-printed multi-line JSON initialize works (sidecar re-serializes compact NDJSON).
pretty_init = json.dumps({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {"protocolVersion": 1}}, indent=2).encode()
code, hdrs, body = req("POST", "/v1/acp", pretty_init)
assert code == 200, f"pretty init failed: {code} {body}"
sid = hdrs.get("Acp-Session-Id") or hdrs.get("acp-session-id")
assert sid, f"missing Acp-Session-Id: {hdrs}"

# Unhashable JSON-RPC id: [] returns 400 cleanly without crashing sidecar.
bad_id = b'{"jsonrpc":"2.0","id":[],"method":"session/new","params":{"cwd":"/tmp","mcpServers":[]}}'
code, _, _ = req("POST", "/v1/acp", bad_id, sid=sid)
assert code == 400, f"unhashable id expected 400, got {code}"

# Cross-route session isolation: /v1/acp session cannot be used or deleted via /v1/acp/other.
snew = b'{"jsonrpc":"2.0","id":2,"method":"session/new","params":{"cwd":"/tmp","mcpServers":[]}}'
code, _, _ = req("POST", "/v1/acp/other", snew, sid=sid)
assert code == 404, f"cross-route POST expected 404, got {code}"
code, _, _ = req("DELETE", "/v1/acp/other", sid=sid)
assert code == 204, f"cross-route DELETE status {code}"

# Original /v1/acp session is still alive after cross-route DELETE and --auth-env is NOT leaked to child!
code, _, body = req("POST", "/v1/acp", snew, sid=sid)
assert code == 200 and "sess-acp-1" in body, f"original session damaged by cross-route DELETE: {code} {body}"
prompt = json.dumps({
    "jsonrpc": "2.0",
    "id": 3,
    "method": "session/prompt",
    "params": {"sessionId": "sess-acp-1", "prompt": [{"type": "text", "text": "env-check:ACP_BASIC_CRED"}]},
}, indent=2).encode()
code, _, body = req("POST", "/v1/acp", prompt, sid=sid)
assert code == 200 and "ENV_ABSENT" in body and "ENV_PRESENT" not in body, f"--auth-env leaked into child: {code} {body}"

code, _, _ = req("DELETE", "/v1/acp", sid=sid)
assert code == 204
PY
    printf 'PASS: sidecar hardening (compact NDJSON, unhashable id 400, route isolation, scrubbed auth env) works\n'

    # 5. RPC commands: add_harness (stdio + http + non-string command rejection), get_harnesses, test_harness, remove_harness.
    cat > "$T/rpc.in" <<EOF
{"id":"h1","type":"add_harness","name":"rpc-stdio","command":["$ACP"]}
{"id":"h2","type":"add_harness","name":"rpc-http","url":"https://127.0.0.1:$port1/v1/acp","caFile":"$T/ca1.pem"}
{"id":"h2b","type":"add_harness","name":"rpc-badcmd","command":["$ACP",123]}
{"id":"h3","type":"get_harnesses"}
{"id":"h4","type":"test_harness","name":"rpc-stdio"}
{"id":"h5","type":"test_harness","name":"rpc-http"}
{"id":"h6","type":"remove_harness","name":"rpc-stdio"}
{"id":"h7","type":"remove_harness","name":"rpc-http"}
{"id":"h8","type":"remove_harness","name":"rpc-http"}
EOF
    pic --mode rpc < "$T/rpc.in" > "$T/rpc.out" 2> "$T/rpc.err" || fail "rpc: $(cat "$T/rpc.err")"
    grep '"id":"h1"' "$T/rpc.out" | grep -q '"success":true.*"kind":"stdio"' || fail "rpc add stdio: $(grep '"id":"h1"' "$T/rpc.out")"
    grep '"id":"h2"' "$T/rpc.out" | grep -q '"success":true.*"kind":"http"' || fail "rpc add http: $(grep '"id":"h2"' "$T/rpc.out")"
    grep '"id":"h2b"' "$T/rpc.out" | grep -q '"success":false' || fail "rpc add non-string command accepted: $(grep '"id":"h2b"' "$T/rpc.out")"
    grep '"id":"h3"' "$T/rpc.out" | grep -q '"name":"rpc-http".*"name":"rpc-stdio"' || fail "rpc get: $(grep '"id":"h3"' "$T/rpc.out")"
    grep '"id":"h4"' "$T/rpc.out" | grep -q '"ok":true,"agentName":"fake-acp","agentVersion":"1.2.3"' || fail "rpc test stdio: $(grep '"id":"h4"' "$T/rpc.out")"
    grep '"id":"h5"' "$T/rpc.out" | grep -q '"ok":true,"agentName":"fake-acp","agentVersion":"1.2.3"' || fail "rpc test http: $(grep '"id":"h5"' "$T/rpc.out")"
    grep '"id":"h6"' "$T/rpc.out" | grep -q '"removed":true' || fail "rpc rm stdio: $(grep '"id":"h6"' "$T/rpc.out")"
    grep '"id":"h7"' "$T/rpc.out" | grep -q '"removed":true' || fail "rpc rm http: $(grep '"id":"h7"' "$T/rpc.out")"
    grep '"id":"h8"' "$T/rpc.out" | grep -q '"removed":false' || fail "rpc rm twice: $(grep '"id":"h8"' "$T/rpc.out")"
    printf 'PASS: RPC commands get_harnesses, add_harness, test_harness, remove_harness work\n'

    # 5. noos proof (pic-inproc): refuses local stdio cleanly, succeeds over remote HTTP+SSE!
    INPROC=${PIC_INPROC:-}
    if [ -z "$INPROC" ] && [ -x "$ROOT/build/pic/inproc/pic" ]; then
        INPROC="$ROOT/build/pic/inproc/pic"
    fi
    if [ -n "$INPROC" ] && [ -x "$INPROC" ]; then
        mkdir -p "$T/inproc-home"
        HOME="$T/inproc-home" "$INPROC" --db "$T/ij" --workspace "$T/ws" harnesses add local-noos -- "$ACP" > /dev/null ||
            fail "inproc add stdio"
        HOME="$T/inproc-home" "$INPROC" --db "$T/ij" --workspace "$T/ws" harnesses test local-noos > /dev/null 2> "$T/inproc-stdio.err" &&
            fail "inproc allowed local stdio harness!"
        grep -q 'cannot start local harness processes' "$T/inproc-stdio.err" ||
            fail "inproc stdio refusal message: $(cat "$T/inproc-stdio.err")"
        HOME="$T/inproc-home" "$INPROC" --db "$T/ij" --workspace "$T/ws" harnesses add rem-noos \
            "https://127.0.0.1:$port1/v1/acp" --ca "$T/ca1.pem" > /dev/null || fail "inproc add http"
        HOME="$T/inproc-home" "$INPROC" --db "$T/ij" --workspace "$T/ws" harnesses test rem-noos > "$T/inproc-http.out" 2> "$T/inproc-http.err" ||
            fail "inproc test http failed: $(cat "$T/inproc-http.err")"
        grep -q '^rem-noos: fake-acp 1\.2\.3 (ACP v1)$' "$T/inproc-http.out" ||
            fail "inproc test http summary: $(cat "$T/inproc-http.out")"
        printf 'PASS: noos build (pic-inproc) refuses local stdio cleanly and passes remote HTTP+SSE ACP\n'
    fi

    pic harnesses remove tlsrem > /dev/null
    stop_sidecars
fi
