#!/usr/bin/env python3
"""Reference stdlib-only HTTP+SSE bridge for local stdio ACP v1 harnesses.

Exposes one or more local stdio ACP commands on /v1/acp (or /v1/acp/<name>) using pic's
HTTP+SSE ACP wire contract:
  - POST with initialize creates a session and returns Acp-Session-Id.
  - POST with session/new forwards to the session's child and returns JSON.
  - POST with session/prompt streams Content-Type: text/event-stream (Transfer-Encoding: chunked),
    delivering session/update notifications, server-to-client JSON-RPC requests, and finally the
    matching session/prompt response as `data: <json-rpc>\n\n`.
  - POST with a client JSON-RPC reply (id without method) or notification (method without id,
    e.g. session/cancel) writes directly to the child's stdin and returns 202 Accepted.
  - DELETE with Acp-Session-Id terminates the session's child process group and returns 204.
"""

from __future__ import annotations

import argparse
import base64
import hmac
import http.server
import json
import os
import queue
import secrets
import shlex
import signal
import socketserver
import ssl
import subprocess
import sys
import threading
import time
from typing import Any


def read_bounded_line(stream: Any, max_bytes: int) -> bytes | None:
    """Reads one newline-terminated line up to max_bytes; returns None on EOF or overflow."""
    buf = bytearray()
    while True:
        chunk = stream.readline(max_bytes - len(buf) + 1)
        if not chunk:
            return bytes(buf) if buf else None
        buf.extend(chunk)
        if buf.endswith(b"\n"):
            return bytes(buf)
        if len(buf) > max_bytes:
            return None


class AcpSession:
    def __init__(self, sid: str, cmd: list[str], cwd: str | None, max_line_bytes: int) -> None:
        self.sid = sid
        self.cmd = cmd
        self.max_line_bytes = max_line_bytes
        self.last_used = time.monotonic()
        self.closed = False
        self.lock = threading.Lock()
        self.write_lock = threading.Lock()
        self.waiters: dict[Any, queue.Queue[dict[str, Any] | None]] = {}
        self.stream_q: queue.Queue[dict[str, Any] | None] | None = None
        self.stream_req_id: Any = None
        self.proc = subprocess.Popen(
            cmd,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            cwd=cwd,
            start_new_session=True,
        )
        self._reader = threading.Thread(target=self._read_loop, daemon=True)
        self._reader.start()

    def touch(self) -> None:
        self.last_used = time.monotonic()

    def send_json(self, payload: bytes) -> None:
        self.touch()
        line = payload.rstrip(b"\r\n") + b"\n"
        with self.write_lock:
            if self.closed or self.proc.stdin is None:
                raise RuntimeError("session closed")
            self.proc.stdin.write(line)
            self.proc.stdin.flush()

    def _read_loop(self) -> None:
        assert self.proc.stdout is not None
        try:
            while not self.closed:
                raw = read_bounded_line(self.proc.stdout, self.max_line_bytes)
                if raw is None:
                    break
                text = raw.strip()
                if not text:
                    continue
                try:
                    msg = json.loads(text.decode("utf-8", errors="replace"))
                except json.JSONDecodeError:
                    continue
                if not isinstance(msg, dict):
                    continue
                self.touch()
                is_response = "id" in msg and "method" not in msg
                with self.lock:
                    if is_response and msg["id"] in self.waiters:
                        q = self.waiters.pop(msg["id"])
                        q.put(msg)
                    elif self.stream_q is not None:
                        if not is_response or msg["id"] == self.stream_req_id:
                            self.stream_q.put(msg)
        finally:
            self.closed = True
            with self.lock:
                for q in self.waiters.values():
                    q.put(None)
                self.waiters.clear()
                if self.stream_q is not None:
                    self.stream_q.put(None)

    def close(self) -> None:
        self.closed = True
        try:
            if self.proc.stdin:
                self.proc.stdin.close()
        except OSError:
            pass
        if self.proc.poll() is None:
            try:
                os.killpg(self.proc.pid, signal.SIGTERM)
            except (ProcessLookupError, PermissionError):
                try:
                    self.proc.terminate()
                except OSError:
                    pass
            try:
                self.proc.wait(timeout=0.5)
            except subprocess.TimeoutExpired:
                try:
                    os.killpg(self.proc.pid, signal.SIGKILL)
                except (ProcessLookupError, PermissionError):
                    try:
                        self.proc.kill()
                    except OSError:
                        pass
                try:
                    self.proc.wait(timeout=1.0)
                except subprocess.TimeoutExpired:
                    pass
        try:
            if self.proc.stdout:
                self.proc.stdout.close()
        except OSError:
            pass
        with self.lock:
            for q in self.waiters.values():
                q.put(None)
            self.waiters.clear()
            if self.stream_q is not None:
                self.stream_q.put(None)


class SidecarState:
    def __init__(
        self,
        default_cmd: list[str] | None,
        harnesses: dict[str, list[str]],
        cwd: str | None,
        expected_auth: str | None,
        auth_scheme: str | None,
        idle_timeout: float,
        max_line_bytes: int,
    ) -> None:
        self.default_cmd = default_cmd
        self.harnesses = harnesses
        self.cwd = cwd
        self.expected_auth = expected_auth
        self.auth_scheme = auth_scheme
        self.idle_timeout = idle_timeout
        self.max_line_bytes = max_line_bytes
        self.lock = threading.Lock()
        self.sessions: dict[str, AcpSession] = {}
        self._stop = threading.Event()
        self._reaper = threading.Thread(target=self._reap_loop, daemon=True)
        self._reaper.start()

    def resolve_cmd(self, path: str) -> list[str] | None:
        clean = path.split("?", 1)[0].rstrip("/")
        if clean == "/v1/acp":
            return self.default_cmd
        prefix = "/v1/acp/"
        if clean.startswith(prefix):
            name = clean[len(prefix) :]
            return self.harnesses.get(name)
        return None

    def check_auth(self, header: str | None) -> bool:
        if self.expected_auth is None:
            return True
        if not header:
            return False
        return hmac.compare_digest(header.strip(), self.expected_auth)

    def create_session(self, cmd: list[str]) -> AcpSession:
        sid = secrets.token_hex(16)
        sess = AcpSession(sid, cmd, self.cwd, self.max_line_bytes)
        with self.lock:
            self.sessions[sid] = sess
        return sess

    def get_session(self, sid: str | None) -> AcpSession | None:
        if not sid:
            return None
        with self.lock:
            sess = self.sessions.get(sid)
            if sess and sess.closed:
                self.sessions.pop(sid, None)
                return None
            return sess

    def delete_session(self, sid: str | None) -> bool:
        if not sid:
            return False
        with self.lock:
            sess = self.sessions.pop(sid, None)
        if sess is None:
            return False
        sess.close()
        return True

    def close_all(self) -> None:
        self._stop.set()
        with self.lock:
            all_sess = list(self.sessions.values())
            self.sessions.clear()
        for sess in all_sess:
            sess.close()

    def _reap_loop(self) -> None:
        while not self._stop.wait(5.0):
            now = time.monotonic()
            expired: list[AcpSession] = []
            with self.lock:
                for sid, sess in list(self.sessions.items()):
                    if sess.closed or (now - sess.last_used) > self.idle_timeout:
                        expired.append(self.sessions.pop(sid))
            for sess in expired:
                sess.close()


class ThreadingHTTPServer(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True
    allow_reuse_address = True


def make_handler(state: SidecarState) -> type[http.server.BaseHTTPRequestHandler]:
    class AcpHandler(http.server.BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, fmt: str, *args: Any) -> None:
            return

        def _send_json(self, code: int, obj: Any, extra: dict[str, str] | None = None) -> None:
            body = json.dumps(obj, separators=(",", ":")).encode("utf-8")
            self.send_response(code)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            for k, v in (extra or {}).items():
                self.send_header(k, v)
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.write(body)

        def _send_empty(self, code: int, extra: dict[str, str] | None = None) -> None:
            self.send_response(code)
            self.send_header("Content-Length", "0")
            for k, v in (extra or {}).items():
                self.send_header(k, v)
            self.send_header("Connection", "close")
            self.end_headers()

        def _require_auth(self) -> bool:
            if state.check_auth(self.headers.get("Authorization")):
                return True
            hdr = {}
            if state.auth_scheme == "Basic":
                hdr["WWW-Authenticate"] = 'Basic realm="pic-acp"'
            else:
                hdr["WWW-Authenticate"] = 'Bearer realm="pic-acp"'
            self._send_json(401, {"error": "unauthorized"}, hdr)
            return False

        def do_DELETE(self) -> None:
            if not self._require_auth():
                return
            if state.resolve_cmd(self.path) is None:
                self._send_json(404, {"error": "unknown ACP path"})
                return
            sid = self.headers.get("Acp-Session-Id")
            state.delete_session(sid)
            self._send_empty(204)

        def do_POST(self) -> None:
            if not self._require_auth():
                return
            cmd = state.resolve_cmd(self.path)
            if cmd is None:
                self._send_json(404, {"error": "unknown ACP path"})
                return
            try:
                clen = int(self.headers.get("Content-Length", "0"))
            except ValueError:
                self._send_json(400, {"error": "invalid Content-Length"})
                return
            if clen <= 0 or clen > state.max_line_bytes:
                self._send_json(413 if clen > state.max_line_bytes else 400, {"error": "invalid body size"})
                return
            raw = self.rfile.read(clen)
            try:
                msg = json.loads(raw.decode("utf-8"))
            except (UnicodeDecodeError, json.JSONDecodeError):
                self._send_json(400, {"error": "invalid JSON"})
                return
            if not isinstance(msg, dict):
                self._send_json(400, {"error": "JSON-RPC object required"})
                return

            method = msg.get("method")
            has_id = "id" in msg
            sid = self.headers.get("Acp-Session-Id")
            sess = state.get_session(sid)
            created = False
            if sess is None and method == "initialize":
                try:
                    sess = state.create_session(cmd)
                    created = True
                except OSError as exc:
                    self._send_json(502, {"error": f"cannot start harness: {exc}"})
                    return
            if sess is None:
                self._send_json(404, {"error": "unknown or expired Acp-Session-Id"})
                return

            # Client reply to a server-to-client request (id without method) or notification (method without id).
            if (has_id and not isinstance(method, str)) or (isinstance(method, str) and not has_id):
                try:
                    sess.send_json(raw)
                except Exception as exc:
                    self._send_json(502, {"error": str(exc)})
                    return
                self._send_empty(202, {"Acp-Session-Id": sess.sid})
                return

            # Streaming session/prompt over chunked SSE (session stays alive across turns and cancels).
            if method == "session/prompt" and has_id:
                stream_q: queue.Queue[dict[str, Any] | None] = queue.Queue()
                req_id = msg["id"]
                with sess.lock:
                    sess.stream_q = stream_q
                    sess.stream_req_id = req_id
                try:
                    sess.send_json(raw)
                except Exception as exc:
                    with sess.lock:
                        if sess.stream_q is stream_q:
                            sess.stream_q = None
                            sess.stream_req_id = None
                    self._send_json(502, {"error": str(exc)})
                    return

                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream")
                self.send_header("Cache-Control", "no-cache")
                self.send_header("Transfer-Encoding", "chunked")
                self.send_header("Acp-Session-Id", sess.sid)
                self.send_header("Connection", "close")
                self.end_headers()

                def send_chunk(chunk: bytes) -> None:
                    self.wfile.write(f"{len(chunk):x}\r\n".encode("ascii") + chunk + b"\r\n")
                    self.wfile.flush()

                try:
                    while True:
                        try:
                            item = stream_q.get(timeout=1.0)
                        except queue.Empty:
                            if sess.closed:
                                break
                            continue
                        if item is None:
                            break
                        frame = f"data: {json.dumps(item, separators=(',', ':'))}\n\n".encode("utf-8")
                        send_chunk(frame)
                        if "id" in item and "method" not in item and item["id"] == req_id:
                            break
                    self.wfile.write(b"0\r\n\r\n")
                    self.wfile.flush()
                except (BrokenPipeError, ConnectionResetError, OSError):
                    pass
                finally:
                    with sess.lock:
                        if sess.stream_q is stream_q:
                            sess.stream_q = None
                            sess.stream_req_id = None
                return

            # Unary request (initialize, session/new, etc.).
            req_id = msg["id"]
            wait_q: queue.Queue[dict[str, Any] | None] = queue.Queue()
            with sess.lock:
                sess.waiters[req_id] = wait_q
            try:
                sess.send_json(raw)
            except Exception as exc:
                with sess.lock:
                    sess.waiters.pop(req_id, None)
                if created:
                    state.delete_session(sess.sid)
                self._send_json(502, {"error": str(exc)})
                return
            try:
                reply = wait_q.get(timeout=30.0)
            except queue.Empty:
                with sess.lock:
                    sess.waiters.pop(req_id, None)
                if created:
                    state.delete_session(sess.sid)
                self._send_json(504, {"error": "timed out waiting for harness"})
                return
            if reply is None:
                if created:
                    state.delete_session(sess.sid)
                self._send_json(502, {"error": "harness exited before answering"})
                return
            self._send_json(200, reply, {"Acp-Session-Id": sess.sid})

    return AcpHandler


def load_auth(auth_env: str | None, auth_file: str | None) -> tuple[str | None, str | None]:
    raw: str | None = None
    if auth_env:
        raw = os.environ.get(auth_env, "").strip()
        if not raw:
            raise SystemExit(f"pic-acp-sidecar: auth env {auth_env} is unset or empty")
    elif auth_file:
        with open(auth_file, "r", encoding="utf-8") as f:
            raw = f.readline().rstrip("\r\n")
        if not raw:
            raise SystemExit(f"pic-acp-sidecar: auth file {auth_file} is empty")
    if raw is None:
        return None, None
    if ":" in raw:
        b64 = base64.b64encode(raw.encode("utf-8")).decode("ascii")
        return f"Basic {b64}", "Basic"
    return f"Bearer {raw}", "Bearer"


def main() -> int:
    ap = argparse.ArgumentParser(description="HTTP+SSE sidecar for local stdio ACP v1 harnesses")
    ap.add_argument("--host", default="127.0.0.1", help="bind address (default: 127.0.0.1)")
    ap.add_argument("--port", type=int, default=None, help="bind port (default: 0 with --port-file, else 8765)")
    ap.add_argument("--port-file", default=None, help="write the bound port to this file once listening")
    ap.add_argument("--cmd", default=None, help="default ACP stdio command exposed at /v1/acp")
    ap.add_argument("--harness", action="append", default=[], help="named harness NAME=CMD exposed at /v1/acp/NAME")
    ap.add_argument("--cwd", default=None, help="working directory for spawned harness processes")
    ap.add_argument("--auth-env", default=None, help="env var holding user:password (Basic) or token (Bearer)")
    ap.add_argument("--auth-file", default=None, help="file holding user:password (Basic) or token (Bearer) on line 1")
    ap.add_argument("--cert", default=None, help="TLS certificate PEM file")
    ap.add_argument("--key", default=None, help="TLS private key PEM file")
    ap.add_argument("--idle-timeout", type=float, default=600.0, help="idle session timeout in seconds")
    ap.add_argument("--max-line-bytes", type=int, default=4 * 1024 * 1024, help="max NDJSON line/body size")
    args = ap.parse_args()

    if args.auth_env and args.auth_file:
        ap.error("use either --auth-env or --auth-file, not both")
    if bool(args.cert) != bool(args.key):
        ap.error("--cert and --key must be given together")

    default_cmd = shlex.split(args.cmd) if args.cmd else None
    harnesses: dict[str, list[str]] = {}
    for entry in args.harness:
        if "=" not in entry:
            ap.error(f"invalid --harness {entry!r}; expected NAME=CMD")
        hname, hcmd = entry.split("=", 1)
        parsed = shlex.split(hcmd)
        if not hname or not parsed:
            ap.error(f"invalid --harness {entry!r}")
        harnesses[hname] = parsed
    if not default_cmd and not harnesses:
        ap.error("supply --cmd and/or --harness NAME=CMD")

    expected_auth, auth_scheme = load_auth(args.auth_env, args.auth_file)
    state = SidecarState(default_cmd, harnesses, args.cwd, expected_auth, auth_scheme, args.idle_timeout, args.max_line_bytes)

    port = args.port if args.port is not None else (0 if args.port_file else 8765)
    srv = ThreadingHTTPServer((args.host, port), make_handler(state))
    if args.cert and args.key:
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ctx.minimum_version = ssl.TLSVersion.TLSv1_2
        ctx.load_cert_chain(args.cert, args.key)
        srv.socket = ctx.wrap_socket(srv.socket, server_side=True)

    bound_port = srv.server_address[1]
    if args.port_file:
        tmp_path = f"{args.port_file}.tmp.{os.getpid()}"
        with open(tmp_path, "w", encoding="utf-8") as f:
            f.write(f"{bound_port}\n")
        os.replace(tmp_path, args.port_file)

    def handle_sig(_signum: int, _frame: Any) -> None:
        threading.Thread(target=srv.shutdown, daemon=True).start()

    signal.signal(signal.SIGINT, handle_sig)
    signal.signal(signal.SIGTERM, handle_sig)

    try:
        srv.serve_forever()
    finally:
        state.close_all()
        srv.server_close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
