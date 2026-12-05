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
    e.g. session/cancel) writes compact NDJSON to the child's stdin and returns 202 Accepted.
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

STREAM_QUEUE_MAX = 4096


def is_valid_rpc_id(val: Any) -> bool:
    """JSON-RPC 2.0 request/response id must be int (not bool) or str."""
    return isinstance(val, (int, str)) and not isinstance(val, bool)


def clean_route(path: str) -> str:
    return path.split("?", 1)[0].rstrip("/")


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
    def __init__(
        self,
        sid: str,
        route: str,
        cmd: list[str],
        cwd: str | None,
        child_env: dict[str, str],
        max_line_bytes: int,
    ) -> None:
        self.sid = sid
        self.route = route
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
            env=child_env,
            start_new_session=True,
        )
        self._reader = threading.Thread(target=self._read_loop, daemon=True)
        self._reader.start()

    def touch(self) -> None:
        self.last_used = time.monotonic()

    def send_msg(self, msg: dict[str, Any]) -> None:
        """Re-serializes a validated JSON-RPC object as a single compact NDJSON line."""
        self.touch()
        line = json.dumps(msg, separators=(",", ":")).encode("utf-8") + b"\n"
        with self.write_lock:
            if self.closed or self.proc.stdin is None:
                raise RuntimeError("session closed")
            self.proc.stdin.write(line)
            self.proc.stdin.flush()

    def _wake_waiters(self) -> None:
        with self.lock:
            for q in self.waiters.values():
                try:
                    q.put_nowait(None)
                except queue.Full:
                    pass
            self.waiters.clear()
            if self.stream_q is not None:
                try:
                    self.stream_q.put_nowait(None)
                except queue.Full:
                    pass

    def _read_loop(self) -> None:
        assert self.proc.stdout is not None
        overflow = False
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
                has_valid_id = "id" in msg and is_valid_rpc_id(msg["id"])
                is_response = "id" in msg and "method" not in msg
                with self.lock:
                    if is_response and has_valid_id and msg["id"] in self.waiters:
                        q = self.waiters.pop(msg["id"])
                        q.put(msg)
                    elif self.stream_q is not None:
                        if not is_response or (has_valid_id and msg["id"] == self.stream_req_id):
                            try:
                                self.stream_q.put_nowait(msg)
                            except queue.Full:
                                overflow = True
                                break
        finally:
            self.closed = True
            self._wake_waiters()
            if overflow:
                self.close()
            else:
                self._reap_process()

    def _reap_process(self) -> None:
        with self.write_lock:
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
        else:
            try:
                self.proc.wait(timeout=0.1)
            except subprocess.TimeoutExpired:
                pass
        try:
            if self.proc.stdout:
                self.proc.stdout.close()
        except OSError:
            pass

    def close(self) -> None:
        self._reap_process()
        self._wake_waiters()


class SidecarState:
    def __init__(
        self,
        default_cmd: list[str] | None,
        harnesses: dict[str, list[str]],
        cwd: str | None,
        child_env: dict[str, str],
        expected_auth: str | None,
        auth_scheme: str | None,
        idle_timeout: float,
        max_line_bytes: int,
        max_sessions: int,
    ) -> None:
        self.default_cmd = default_cmd
        self.harnesses = harnesses
        self.cwd = cwd
        self.child_env = child_env
        self.expected_auth = expected_auth
        self.auth_scheme = auth_scheme
        self.idle_timeout = idle_timeout
        self.max_line_bytes = max_line_bytes
        self.max_sessions = max_sessions
        self.lock = threading.Lock()
        self.sessions: dict[str, AcpSession] = {}
        self._stop = threading.Event()
        self._reaper = threading.Thread(target=self._reap_loop, daemon=True)
        self._reaper.start()

    def resolve_route(self, path: str) -> tuple[str, list[str]] | None:
        route = clean_route(path)
        if route == "/v1/acp":
            return (route, self.default_cmd) if self.default_cmd is not None else None
        prefix = "/v1/acp/"
        if route.startswith(prefix):
            name = route[len(prefix) :]
            cmd = self.harnesses.get(name)
            return (route, cmd) if cmd is not None else None
        return None

    def check_auth(self, header: str | None) -> bool:
        if self.expected_auth is None:
            return True
        if not header:
            return False
        return hmac.compare_digest(header.strip(), self.expected_auth)

    def create_session(self, route: str, cmd: list[str]) -> AcpSession | None:
        expired: list[AcpSession] = []
        with self.lock:
            for sid, s in list(self.sessions.items()):
                if s.closed:
                    expired.append(self.sessions.pop(sid))
            if len(self.sessions) >= self.max_sessions:
                cap_hit = True
            else:
                cap_hit = False
        for s in expired:
            s.close()
        if cap_hit:
            return None
        sid = secrets.token_hex(16)
        sess = AcpSession(sid, route, cmd, self.cwd, dict(self.child_env), self.max_line_bytes)
        with self.lock:
            if len(self.sessions) >= self.max_sessions:
                too_many = True
            else:
                self.sessions[sid] = sess
                too_many = False
        if too_many:
            sess.close()
            return None
        return sess

    def get_session(self, sid: str | None, route: str) -> AcpSession | None:
        if not sid:
            return None
        dead: AcpSession | None = None
        with self.lock:
            sess = self.sessions.get(sid)
            if sess is None:
                return None
            if sess.closed:
                dead = self.sessions.pop(sid, None)
                sess = None
            elif sess.route != route:
                return None
        if dead is not None:
            dead.close()
        return sess

    def delete_session(self, sid: str | None, route: str) -> bool:
        if not sid:
            return False
        with self.lock:
            sess = self.sessions.get(sid)
            if sess is None or sess.route != route:
                return False
            self.sessions.pop(sid, None)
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
                    with sess.lock:
                        streaming = sess.stream_q is not None
                    if sess.closed or (not streaming and (now - sess.last_used) > self.idle_timeout):
                        expired.append(self.sessions.pop(sid))
            for sess in expired:
                sess.close()


class ThreadingHTTPServer(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True
    allow_reuse_address = True


def make_handler(state: SidecarState) -> type[http.server.BaseHTTPRequestHandler]:
    class AcpHandler(http.server.BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"
        timeout = 30.0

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
            resolved = state.resolve_route(self.path)
            if resolved is None:
                self._send_json(404, {"error": "unknown ACP path"})
                return
            route, _ = resolved
            sid = self.headers.get("Acp-Session-Id")
            state.delete_session(sid, route)
            self._send_empty(204)

        def do_POST(self) -> None:
            if not self._require_auth():
                return
            resolved = state.resolve_route(self.path)
            if resolved is None:
                self._send_json(404, {"error": "unknown ACP path"})
                return
            route, cmd = resolved
            try:
                clen = int(self.headers.get("Content-Length", "0"))
            except ValueError:
                self._send_json(400, {"error": "invalid Content-Length"})
                return
            if clen <= 0 or clen > state.max_line_bytes:
                self._send_json(413 if clen > state.max_line_bytes else 400, {"error": "invalid body size"})
                return
            try:
                raw = self.rfile.read(clen)
            except OSError:
                return
            try:
                msg = json.loads(raw.decode("utf-8"))
            except (UnicodeDecodeError, json.JSONDecodeError):
                self._send_json(400, {"error": "invalid JSON"})
                return
            if not isinstance(msg, dict):
                self._send_json(400, {"error": "JSON-RPC object required"})
                return

            has_id = "id" in msg
            if has_id and not is_valid_rpc_id(msg["id"]):
                self._send_json(400, {"error": "invalid JSON-RPC id"})
                return
            method = msg.get("method")
            if "method" in msg and not isinstance(method, str):
                self._send_json(400, {"error": "invalid JSON-RPC method"})
                return

            sid = self.headers.get("Acp-Session-Id")
            sess = state.get_session(sid, route)
            created = False
            if sess is None and method == "initialize" and has_id:
                try:
                    sess = state.create_session(route, cmd)
                except OSError as exc:
                    self._send_json(502, {"error": f"cannot start harness: {exc}"})
                    return
                if sess is None:
                    self._send_json(503, {"error": "too many active sessions"})
                    return
                created = True
            if sess is None:
                self._send_json(404, {"error": "unknown or expired Acp-Session-Id"})
                return

            # Client reply to a server-to-client request (id without method) or notification (method without id).
            if (has_id and not isinstance(method, str)) or (isinstance(method, str) and not has_id):
                try:
                    sess.send_msg(msg)
                except Exception as exc:
                    self._send_json(502, {"error": str(exc)})
                    return
                self._send_empty(202, {"Acp-Session-Id": sess.sid})
                return

            if not (has_id and isinstance(method, str)):
                self._send_json(400, {"error": "invalid JSON-RPC message"})
                return

            # Streaming session/prompt over chunked SSE (session stays alive across turns and cancels).
            if method == "session/prompt":
                stream_q: queue.Queue[dict[str, Any] | None] = queue.Queue(maxsize=STREAM_QUEUE_MAX)
                req_id = msg["id"]
                with sess.lock:
                    sess.stream_q = stream_q
                    sess.stream_req_id = req_id
                try:
                    sess.send_msg(msg)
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

                last_send = time.monotonic()
                try:
                    while True:
                        try:
                            item = stream_q.get(timeout=1.0)
                        except queue.Empty:
                            if sess.closed:
                                break
                            now = time.monotonic()
                            sess.last_used = now
                            if now - last_send >= 15.0:
                                send_chunk(b": keepalive\n\n")
                                last_send = now
                            continue
                        if item is None:
                            break
                        frame = f"data: {json.dumps(item, separators=(',', ':'))}\n\n".encode("utf-8")
                        send_chunk(frame)
                        now = time.monotonic()
                        last_send = now
                        sess.last_used = now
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
            wait_q: queue.Queue[dict[str, Any] | None] = queue.Queue(maxsize=1)
            with sess.lock:
                sess.waiters[req_id] = wait_q
            try:
                sess.send_msg(msg)
            except Exception as exc:
                with sess.lock:
                    sess.waiters.pop(req_id, None)
                if created:
                    state.delete_session(sess.sid, route)
                self._send_json(502, {"error": str(exc)})
                return
            try:
                reply = wait_q.get(timeout=30.0)
            except queue.Empty:
                with sess.lock:
                    sess.waiters.pop(req_id, None)
                if created:
                    state.delete_session(sess.sid, route)
                self._send_json(504, {"error": "timed out waiting for harness"})
                return
            if reply is None:
                if created:
                    state.delete_session(sess.sid, route)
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
    ap.add_argument("--max-line-bytes", type=int, default=32 * 1024 * 1024, help="max NDJSON line/body size")
    ap.add_argument("--max-sessions", type=int, default=64, help="max concurrent active sessions")
    args = ap.parse_args()

    if args.auth_env and args.auth_file:
        ap.error("use either --auth-env or --auth-file, not both")
    if bool(args.cert) != bool(args.key):
        ap.error("--cert and --key must be given together")
    if args.max_sessions < 1:
        ap.error("--max-sessions must be >= 1")

    def parse_cmd(raw: str) -> list[str]:
        if os.path.isfile(raw) and os.access(raw, os.X_OK):
            return [raw]
        return shlex.split(raw)

    default_cmd = parse_cmd(args.cmd) if args.cmd else None
    harnesses: dict[str, list[str]] = {}
    for entry in args.harness:
        if "=" not in entry:
            ap.error(f"invalid --harness {entry!r}; expected NAME=CMD")
        hname, hcmd = entry.split("=", 1)
        parsed = parse_cmd(hcmd)
        if not hname or not parsed:
            ap.error(f"invalid --harness {entry!r}")
        harnesses[hname] = parsed
    if not default_cmd and not harnesses:
        ap.error("supply --cmd and/or --harness NAME=CMD")

    expected_auth, auth_scheme = load_auth(args.auth_env, args.auth_file)
    if args.auth_env:
        os.environ.pop(args.auth_env, None)
    child_env = {k: v for k, v in os.environ.items() if k != args.auth_env}

    state = SidecarState(
        default_cmd,
        harnesses,
        args.cwd,
        child_env,
        expected_auth,
        auth_scheme,
        args.idle_timeout,
        args.max_line_bytes,
        args.max_sessions,
    )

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
