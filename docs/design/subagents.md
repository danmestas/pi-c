# Subagents and ACP harnesses

Status: Slice 1 (ACP protocol engine, dual transport, harness registry, sidecar) built 2026-12-02;
Slice 2 (`pic acp` server & unified driver) and Slice 3 (parent-operator tools, steering,
interactive `/agents` TUI) planned.

Tier: bundled  Clock: none  Record: journal & picu_harness  Default: read-only children, depth 1

## Goal

Every subagent `pic` runs speaks ACP v1 uniformly — whether it is another `pic` child or forked
conversation (via `pic acp` in Slice 2) or an external ACP coding harness (`agy acp`,
`claude-agent-acp`, `codex-acp`, `opencode acp`, or a remote harness behind Valet or a sidecar).
A thin driver seam sits above the transport so additional agent protocols (such as A2A) can plug
in later without changing parent orchestration or UI code. `noos` builds (`PIC_CODEMODE_INPROC` /
builds without child processes) stay first-class over remote HTTP+SSE.

## Dual-transport ACP seam (Slice 1)

`src/acp_wire.c` is a zero-OS ACP v1 JSON-RPC 2.0 state machine with zero POSIX process calls
(`fork`, `exec`, `kill`, `waitpid`):

- **Local stdio seam (`pic_acp_pipe_ops`)**: `src/acp_stdio.c` spawns a harness in its own process
  group (`setpgid`), augments `PATH` pre-fork via `pic_host_path()`, exchanges NDJSON over
  `O_CLOEXEC` pipes with a 4 MB line cap and `poll()` cancellation on `stop_fd`, and stops the
  process group cleanly (close stdin, `SIGTERM`, `SIGKILL`, `waitpid`). Hosted builds register
  `pic_acp_host_pipes` in `src/main.c`; `noos` builds omit it so local stdio targets fail closed
  with a message directing the user to a remote ACP URL.
- **Remote HTTP+SSE transport**: built into `src/acp_wire.c` over `http.c` and `net.c`
  (`pic_net_new_ca`), supporting per-harness `--ca` pinning, IP-SAN certificates, and sealed HTTP
  Basic or Bearer credentials in every build including `noos`.

### Remote HTTP+SSE wire contract

1. `initialize` and `session/new`: `POST {url}` with `Content-Type: application/json`,
   `Accept: application/json, text/event-stream`, optional `Authorization`, and `Acp-Session-Id`
   (captured from the server's `Acp-Session-Id` response header on `initialize` or `session/new`).
   A live `Acp-Session-Id` stays alive across multiple sequential `session/prompt` turns and
   after `session/cancel`, closing only on `DELETE {url}` or idle timeout.
2. `session/prompt`: `POST {url}` carrying `Acp-Session-Id`. The server answers either a single
   JSON response or `Content-Type: text/event-stream`, emitting each `session/update` notification
   and each server-to-client JSON-RPC request (`fs/read_text_file`, `fs/write_text_file`,
   `session/request_permission`) as `data: <json-rpc>\n\n` until the matching `session/prompt`
   response arrives.
3. Server-to-client replies: `pic` validates workspace containment and read-only policy locally,
   then sends its JSON-RPC response back via a short secondary `POST {url}` carrying
   `Acp-Session-Id` (receiving HTTP `202 Accepted`) while the SSE stream remains open.
4. `session/cancel`: `POST {url}` with `Acp-Session-Id` and the `session/cancel` JSON-RPC
   notification when `stop_fd` fires or the user interrupts. A subsequent `session/prompt` on the
   same live session immediately steers or redirects the subagent.
5. Close: best-effort `DELETE {url}` with `Acp-Session-Id` so the remote proxy or sidecar reaps
   its child process group.

### Multi-turn control and token efficiency primitives

- **Terse non-human-operator prompt**: `pic_acp_session_new` carries an optional
  `_meta.systemPrompt` so subagents know their caller is another agent and return concise,
  structured results without human-facing chatter. For harnesses that do not advertise native
  `systemPrompt` capability, `pic_acp_prepend_preamble` prepends the terse preamble on the first
  prompt turn.
- **Full parent-as-human-operator control**: a single live `pic_acp_conn` + `session_id` supports
  multiple sequential `pic_acp_prompt` turns, mid-turn `session/cancel` followed by a steering
  `session/prompt`, and blocking `on_permission` callbacks that receive `stop_fd` so permission
  decisions can wait on the parent LLM or a human in the TUI/phone without hanging on cancel.
- **Security invariants**:
  - Saved harnesses live in `~/.pic/pic.sqlite` (`picu_harness`). Remote keys and HTTP Basic
    passwords are sealed via `pic_cred_login` under reserved internal provider `"_acp_<name>"`
    (hidden from `pic keys`, wiped in memory after open, deleted on URL change or removal).
  - In `read_only` mode, `fs/write_text_file` fails closed (`-32000 permission denied: read-only`)
    and `session/request_permission` returns `{"outcome":{"outcome":"cancelled"}}`.
  - `fs/read_text_file` and `fs/write_text_file` paths are canonicalized against the workspace
    root; `..` escapes and symlinks leaving the workspace are refused before any file I/O runs.
  - Untrusted metadata (`agentInfo`, `capabilities`, tool titles, `subagent_update` labels) is
    stripped of ANSI CSI/OSC and C0/C1 controls before storage or display.

## `pic acp` and parent-operator orchestration (Slices 2 & 3, planned)

- **Slice 2 (`pic acp`)**: exposes `pic` itself as an ACP v1 server (both fresh and forked
  conversations) so `pic` children speak the exact same protocol as external harnesses, behind a
  clean driver seam ready for future A2A drivers.
- **Slice 3 (parent-operator control & interactive UI)**:
  - Parent LLM acts as the subagent's human operator: spawn (read-only by default, depth 1, turn
    and dollar caps), inspect live streams, stop mid-task, interrupt and steer, send follow-up
    turns, and approve or deny `session/request_permission` requests.
  - Subharnesses can communicate back to the parent with optional parent steering.
  - Interactive TUI (`/agents`) and paired phone (`pic remote`) surface live subagent streams,
    `subagent_update` status and spend, permission prompts, and direct stop/steer controls.
