# Subagents

Delegate tasks from a pic conversation to other pic sessions (fresh or forked) or to any saved ACP
harness, local stdio or remote HTTP+SSE. Every subagent runs through the same protocol seam, so the
parent model and the person at the terminal control every subharness uniformly.

## Parent-operator tools

When `subagents.enabled` is true (the default), conversations offer five tools:

- `agent`: start a subagent with `task`, optional role definition `as`, `harness` (default
  `subagents.defaultHarness`, usually `pic`), `model`, `thinking`, `context` (`fresh` or `fork`),
  `permissionMode` (`read-only` default, `ask-parent`, `ask-user`, `allow`), `mode` (`follow_up`
  default, `steer`, `wait`), `maxTurns`, `maxSpend`, and `title`.
- `agent_inspect`: inspect one subagent by `id` (state, live streamed output with optional `offset`
  and `limit` byte pagination, tool summary, mirrored descendants, pending permission request,
  tokens, and cost), or omit `id` to list every subagent in the conversation.
- `agent_steer`: send a new `message` to a live subagent on its existing session with `delivery`
  (`interrupt`, default, cancels any running turn and runs immediately; `queue` appends to the
  subagent's FIFO queue so the current turn finishes and reports first).
- `agent_stop`: cancel the running turn (`action: "cancel"`, keeping the session idle and
  steerable) or terminate the subagent permanently (`action: "terminate"`, default).
- `agent_permission`: approve (`allow`, `allow_always`) or deny (`deny`) a subagent's pending
  permission request.

Outputs larger than 50 KB are truncated inline when returned or delivered to the inbox; the full
output stays available through `agent_inspect` with `offset` and `limit`.

## Event-driven delivery in both directions

All agent and subagent communication is purely event-driven with no polling loops or timers:

- **Subagent to main agent and clients**: by default (`mode: "follow_up"`), `agent` returns
  immediately while the subagent runs in the background. Completion reports, errors, spend stops,
  and `ask-parent` permission requests queue cleanly on the main conversation's inbox (waking it
  when idle or arriving at the next turn boundary when busy). Pass `mode: "steer"` to interrupt the
  main agent on report, or `mode: "wait"` to block synchronously. Every state change, tool event,
  mirrored descendant update, and permission transition also pushes a `subagent_update` JSON event
  immediately to `pic --mode rpc`, `pic --json`, and the terminal interface.
- **Main agent, terminal, CLI, and phone to subagent**: in-process and cross-process controls
  (`agent_steer`, `agent_stop`, `agent_permission`, `pic agents`, `/agents`, `/asks`, and phones)
  wake the live subagent immediately via OS file-watch events (`kqueue` on macOS, `inotify` on
  Linux) and condition variables. The main agent or user can either `queue` multiple messages in
  FIFO order or `interrupt` the running turn immediately on the same live ACP session.

## Non-human operator prompt and roles

When `subagents.terseMode` is true (the default), pic gives every subagent a concise non-human
operator prompt so it omits pleasantries and narration and reports concrete findings and an explicit
status line (`DONE`, `BLOCKED`, or `NEEDS_DECISION`). Harnesses that advertise native system prompt
support receive it via session metadata; others receive it prepended to the opening prompt.

Named agent definitions (`as`) are loaded from `.pic/agents/NAME.md` and `.claude/agents/NAME.md`
in trusted workspaces, then `~/.pic/agents/NAME.md`. Optional YAML frontmatter sets defaults for
`harness`, `model`, `thinking`, `permissionMode`, `maxTurns`, and `maxSpend`, and the markdown body
is appended to the subagent's system prompt. Untrusted project directories are ignored.

## Permissions and inbox steering

Subagents default to `read-only`, which blocks file writes and permission prompts at the protocol
layer. Under `ask-parent` or `ask-user`, a permission prompt moves the subagent to
`requires_action`, opens a question in `/asks`, and (under `ask-parent`) notifies the parent
conversation via its inbox. Whichever side answers first — the parent LLM via `agent_permission`,
a person in `/agents` or `/asks`, `pic agents allow|deny`, or a phone — unblocks the subharness.

Under `mode: "steer"` or `"follow_up"`, `agent` returns immediately while the subharness runs in
the background. When a turn finishes, pic posts a structured summary back to the parent
conversation's inbox.

## Interactive `/agents` panel and CLI

Type `/agents` in the terminal interface to watch live and recent subagents, including indented
rows for mirrored descendant subagents reported over ACP:

- `Enter`: inspect the selected subagent's output, tools, and pending permissions.
- `s`: type and send an interrupting steering message inline.
- `q`: type and queue a follow-up message in FIFO order inline.
- `x` / `X`: cancel a running turn (or stop an idle subagent) / terminate permanently.
- `a` / `A` / `d`: allow once, allow always, or deny a pending permission request.
- `r`: refresh the list.

Direct commands work from both the terminal and the command line: `/agents inspect ID`,
`/agents steer ID [--queue|--interrupt] MSG`, `/agents stop ID [--cancel]`,
`/agents allow ID [--always]`, `/agents deny ID`, and `pic agents [list] [--json]`,
`pic agents inspect ID`, `pic agents steer ID [--queue|--interrupt] MSG`,
`pic agents stop ID [--cancel]`, `pic agents allow ID [--always]`, `pic agents deny ID`.

## Limits and hooks

- `subagents.maxDepth` (1 to 3, default 1) limits nesting via `PIC_SUBAGENT_DEPTH`.
- `subagents.maxConcurrent` (1 to 16, default 4) limits active subagents per conversation.
- `subagents.maxSpend` (USD, 0 unlimited) caps total top-level subagent spend per conversation
  without double-counting mirrored descendants.
- Command hooks `SubagentStart` (blocking on exit 2 or `decision: "block"`) and `SubagentStop`
  match against the harness or role name.
