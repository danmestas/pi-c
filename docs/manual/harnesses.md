# ACP harnesses

`pic` can save and connect to external Agent Client Protocol (ACP v1) coding harnesses, either as
local stdio programs or as remote HTTP+SSE endpoints (such as Valet or `tools/pic-acp-sidecar.py`).

## Saving harnesses

Save a local stdio ACP harness with `--` before its command:

```sh
pic harnesses add agy -- agy acp
pic harnesses add codex -- codex-acp
```

Save a remote HTTP+SSE ACP harness with its URL, optional authentication (`--key` for Bearer or
`--basic` for HTTP Basic, read with echo off or from stdin), and optional pinned CA certificate
(`--ca PATH`):

```sh
pic harnesses add remote-agy https://10.0.0.5:8443/v1/acp --basic --ca ~/valet-ca.pem
```

Remote credentials are sealed in `~/.pic/pic.sqlite` under an internal harness row and are never
printed, logged, or listed by `pic keys`. Changing a harness's URL without passing a new credential
removes the previous key so credentials are never sent to a different host.

## Listing, testing and removing

- `pic harnesses` or `pic harnesses list` lists every saved harness, its transport (`stdio` or
  `http`), target command or URL, last probed agent name and version, last observed quota windows,
  pinned CA, and auth state. Add `--json` for machine-readable output.
- `pic harnesses test NAME` connects to `NAME`, runs the ACP `initialize` handshake, records the
  agent's name, version, and capabilities, and prints a summary (exiting 1 if the handshake fails).
- `pic harnesses remove NAME` forgets the harness and deletes any sealed credential stored for it.

## Serving pic over ACP

`pic acp` runs `pic` itself as an ACP v1 JSON-RPC 2.0 server over stdio so any ACP client (or
`pic` itself) can drive `pic` sessions with the same protocol as external harnesses:

```sh
pic acp -C /path/to/workspace
```

`pic acp` supports `initialize`, `session/new`, `session/load`, `session/resume`, `session/list`,
`session/close`, `session/prompt`, mid-task `session/cancel`, live `session/update` notifications
(text, thinking, tool calls, updates, and token usage), and bidirectional
`session/request_permission` mapped to `pic`'s durable ask and permission-mode gates. A
subagent's permission ask reaches the client the same way, also when it comes after the turn that
started the subagent has ended; the client may answer it between turns.

In `session/new`, `pic acp` advertises and accepts ACP spec top-level `systemPrompt`
(`{"mode": "append"|"override", "content": [{"type": "text", "text": "..."}]}`), always treated
strictly as literal text, falling back to `_meta.systemPrompt` (a string or `{"replace", "append"}`)
when absent. When talking to external harnesses that advertise `sessionCapabilities.systemPrompt`,
`pic` sends the spec `systemPrompt` field directly and captures live `usage_update` notifications
(context window usage and USD cost). Under `_meta.pic`, clients may pass `forkFrom` (and optional
`forkAt`), `model`, `thinking`, `permissionMode`, `maxRequests`, and `db` to fork an existing `pic`
conversation or share a journal.

When opening or testing the built-in `"pic"` harness (`pic harnesses test pic`), `pic` launches
itself as `pic acp` automatically unless a custom `"pic"` row is saved in `~/.pic/pic.sqlite`
(for example, a remote HTTP+SSE `pic acp` sidecar in process-free builds).

## Remote sidecar and process-free builds

In builds that cannot spawn local child processes (`make pic-inproc` / `noos` builds), local stdio
harnesses fail cleanly and direct you to a remote ACP URL. Remote HTTP+SSE harnesses work
identically in every build.

To expose a local stdio ACP harness (including `pic acp`) over HTTP+SSE with optional HTTP Basic
auth and TLS, run the reference stdlib-only sidecar:

```sh
ACP_AUTH='alice:secret' python3 tools/pic-acp-sidecar.py \
  --harness 'pic=pic acp' --auth-env ACP_AUTH --cert server.pem --key server.key
```

## RPC commands

RPC clients can manage harnesses with `get_harnesses`, `add_harness`, `remove_harness`, and
`test_harness` (see [RPC commands](../reference/rpc-commands.md)).
