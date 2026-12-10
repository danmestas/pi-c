# Subagents

Delegate tasks from a pic conversation to other pic sessions (fresh or forked) or to any saved ACP
harness, local stdio or remote HTTP+SSE. Every subagent runs through the same protocol seam, so the
parent model and the person at the terminal control every subharness uniformly.

## Parent-operator tools

When `subagents.enabled` is true (the default), conversations offer five tools:

- `agent`: start a subagent (`pic`, fresh or forked) or subharness (any saved external ACP harness)
  with `task`, optional slug hint `name`, role definition `as`, `harness` (default
  `subagents.defaultHarness`, usually `pic`), `model`, `thinking`, `context` (`fresh` or `fork`),
  `permissionMode` (`read-only` default, `ask-parent`, `ask-user`, `allow`), `mode` (`follow_up`
  default, `steer`, `wait`), inline `systemPrompt` and `systemPromptMode` (`append` default or
  `override`), `maxTurns`, `maxSpend`, and `title`. Each child gets a readable slug id such as
  `claude/acp-exports`, `pic/audit-tests`, or `pic-fork/debug-loop` (deduplicated with `-2`, `-3`,
  and so on).
- `agent_inspect`: inspect one subagent or subharness by `id` (exact id or unique suffix/prefix;
  includes live state, structured `transcript` items, `activeTool`, `toolCount`, context usage,
  streamed output with optional `offset` and `limit` byte pagination, tool summary, mirrored
  descendants, pending permission request, tokens, and cost), or omit `id` to list every child in
  the conversation. Do not poll `agent_inspect` to wait for completion — reports arrive
  automatically as queued follow-ups.
- `agent_steer`: send a new `message` to a live subagent on its existing session with `delivery`
  (`interrupt`, default, cancels any running turn and runs immediately; `queue` appends to the
  subagent's FIFO queue so the current turn finishes and reports first).
- `agent_stop`: cancel the running turn (`action: "cancel"`, keeping the session idle and
  steerable) or terminate the subagent permanently (`action: "terminate"`, default).
- `agent_permission`: approve (`allow`, `allow_always`) or deny (`deny`) a subagent's pending
  permission request.

Outputs larger than 50 KB are truncated inline when returned or delivered to the inbox; the full
output stays available through `agent_inspect` with `offset` and `limit`.

## Portal Mode

Portal Mode lets you step directly into any live or completed subagent or ACP subharness (`claude`,
`agy`, `codex`, `pic`, or a remote `noos` HTTP+SSE sidecar) using pic's own full-height scrollable
transcript, markdown/tool rendering, and bottom editor — kept completely separate from the parent
conversation's transcript:

- Enter via `Enter` on any row in `/agents`, `/portal SLUG` (exact id, unique suffix, or unique
  prefix), `/portal HARNESS [allow|ask-user|read-only]` (spawns a fresh interactive ACP session
  immediately), `Ctrl+G` from an empty prompt when a subagent is active or needs permission,
  `/resume` (which lists resumable portals alongside native conversations), `pic --harness NAME`,
  `pic --portal ID`, or `pic -c` (which reopens the most recently updated portal when it is newer
  than any native conversation).
- Opening a stopped portal over a harness that supports ACP `session/resume` or `session/load`
  (including `claude`, `agy`, and `pic`) automatically reconnects the saved session with its prior
  transcript intact; `/restart` inside Portal Mode also reopens the same portal after restarting.
- Inside Portal Mode:
  - A one-line header and two-line telemetry footer show the kind (`subagent`, `subagent (fork)`,
    `subharness`, `subharness (remote)`), slug, permission mode, tool count, context usage, cost,
    active model (and thinking/effort level when set), and live state.
  - `/model [NAME]`, `/thinking [LEVEL]`, and `/permissions [allow|ask-user|ask-edits|read-only]`
    inspect or change the live idle subagent's model, effort level, and permission mode over ACP
    without restarting the session. Without arguments, `/model` (or `Alt+P`, or clicking the model
    in the footer) opens the interactive model picker populated from the models the harness
    advertised, `Ctrl+P` / `Shift+Ctrl+P` cycle through the portal's models, and `Shift+Tab`
    cycles through the portal's thinking efforts; `/thinking` without arguments lists the available
    effort levels.
  - `Enter` sends a prompt immediately when idle or queues it cleanly when running (`Queued:` row
    above the editor); `Alt+Enter` (or `/interrupt MSG` / `/steer MSG`) cancels the current turn
    and steers immediately on the same live ACP session.
  - `Esc` cancels a running turn while keeping you in the portal, or exits Portal Mode when idle
    (when launched via `pic --harness`, `Esc` reminds you to use `Ctrl+D` twice to exit).
  - `Ctrl+B` or `/back` (alias `/exit-portal`) returns immediately to the parent conversation with
    its transcript untouched.
  - When a portaled subharness runs under `ask-user` or `ask-parent` and enters `requires_action`,
    an inline permission bar appears right above the editor; press `a` (allow), `A` (allow always),
    or `d` (deny) when the editor is empty, or type `/allow`, `/allow-always`, or `/deny`.

Clients can also open Portal Mode programmatically via the `spawn_subagent` RPC command with
`portal: true` (or `mode: "portal"`, with `task` optional). Portal sessions start idle ready for
human turns, default to `permissionMode: "allow"` (or your configured `permissionMode` setting,
with explicit `ask-user` or `read-only` always available), skip the non-human operator preamble,
auto-title from your first prompt, never post completion banners into the parent conversation's
inbox, and stream live `subagent_update` deltas and durable structured `transcript` items over pure
RPC.

## Live Subagents HUD

Outside Portal Mode, whenever one or more subagents in the current conversation are `running` or
`requires_action`, pic renders a compact live HUD strip right above the editor (up to 4 active rows
plus `+N more`, collapsing to zero rows as soon as all settle). Each row shows its kind, slug,
active tool or permission prompt, tool count, elapsed time, and cost or context usage — updated
purely from pushed `subagent_update` events with zero polling. Press `Ctrl+G` on an empty prompt to
jump straight into a waiting permission portal, the sole active subagent, or `/agents`.

Tool calls for `agent`, `agent_inspect`, `agent_steer`, `agent_stop`, and `agent_permission` render
as compact structured cards in the main transcript; press `Ctrl+O` to expand full raw details.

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

When `subagents.terseMode` is true (the default), pic gives every non-portal subagent a concise
non-human operator prompt so it omits pleasantries and narration and reports concrete findings and
an explicit status line (`DONE`, `BLOCKED`, or `NEEDS_DECISION`). Custom instructions compose in
order: terse preamble, global `subagents.systemPrompt`, role body, and inline `systemPrompt` (or
only the caller's prompt when `systemPromptMode` is `"override"`). Harnesses advertising ACP spec
`sessionCapabilities.systemPrompt` receive top-level `systemPrompt: {"mode", "content"}`; legacy
harnesses receive `_meta.systemPrompt` or a prompt preamble fallback.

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

- `Enter`: open Portal Mode for the selected subagent or subharness.
- `s`: type and send an interrupting steering message inline.
- `q`: type and queue a follow-up message in FIFO order inline.
- `x` / `X`: cancel a running turn (or stop an idle subagent) / terminate permanently.
- `a` / `A` / `d`: allow once, allow always, or deny a pending permission request.
- `r`: refresh the list.

Direct commands work from both the terminal and the command line: `/portal [SLUG|HARNESS]`,
`/back`, `/to SLUG [--interrupt] MSG`, `/agents inspect ID`,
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
