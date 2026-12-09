# JSON events

The event lines `pic --json` and `pic --mode rpc` write to stdout, as Pi's JSON mode does. Each is
one JSON object with a `type`.

| Event | When |
|---|---|
| `agent_start` | a request starts |
| `agent_end` | a request ends; `status` and, for a cut-short request, `stopReason` (such as `request_cap`); from `pic attach`, `status` `interrupted` when the pic running it stopped before it ended (an `agent_start` follows if another takes it up); pic's `verdict` (`pass`, `fail`, `unknown`) when the workspace's verify command judged an answered request |
| `agent_settled` | RPC mode: the request and everything it queued have finished |
| `turn_start` | a reply request starts |
| `turn_end` | a reply request and its tool calls have finished |
| `message_start` | a message starts; a user message from elsewhere carries `origin` (`remote:DEVICE` for a phone, or an inbox sender) |
| `message_update` | streamed text or thinking; `pic attach` sends the text (not thinking) of a reply another pic is streaming |
| `message_end` | a message is complete |
| `tool_execution_start` | a tool call starts; a call a codemode script made carries `parentToolCallId`, its script's call, and the id `SCRIPT/N` |
| `tool_execution_update` | a tool call's partial output (`parentToolCallId` as above); not sent for a tool a PostToolUse hook matches, since the hook may replace the result |
| `tool_execution_end` | a tool call's result (`parentToolCallId` as above); for a tool a PostToolUse hook matches, sent after the hooks with the text a hook replaced it with, or withheld if they did not finish ([hooks](../manual/hooks.md)) |
| `auto_retry_start` | a failed reply request will be retried |
| `auto_retry_end` | a retried reply request succeeded (`success` true, `attempt`) or stopped retrying (`success` false, `finalError`) |
| `entry_appended` | a journal entry committed during a run, in Pi's session entry shape (`entry`) |
| `credential_locked` | pic's, RPC mode: the model's key is sealed in the credential store, which is locked; `provider`; the prompt or compaction fails at once, and `unlock` opens the store |
| `key_failure` | pic's, with `--hold-key-failures`: a reply was refused for its key; `request`, `provider`, `credential`, `label`, `state` (invalid, credit, limited), `status`, `until`, `errorMessage`; the request stays unfinished |
| `compaction_start` | a compaction starts; `reason` (such as `lapse`) |
| `compaction_end` | a compaction ends |
| `summarization_retry_scheduled` | a failed compaction or branch-summary request will be retried (`attempt`, `maxAttempts`, `delayMs`, `errorMessage`) |
| `summarization_retry_attempt_start` | a scheduled compaction or branch-summary retry attempt starts (`source`, plus `reason` for compaction) |
| `summarization_retry_finished` | a compaction or branch-summary retry sequence ended |
| `queue_update` | the steering and follow-up queues changed |
| `queue_returned` | a queued message came back, for example because a hook blocked it |
| `bash_execution_update` | a bash command's output so far |
| `session_info_changed` | RPC mode: the conversation's name changed |
| `thinking_level_changed` | RPC mode: the thinking level changed |
| `subagent_update` | a subagent or subharness spawned, streamed output/thinking/tool/usage activity, changed state, requested or settled a permission, or finished (`subagentId`, `parentSession`, `kind`, `harness`, `transport`, `contextMode`, `title`, `state`, `running`, `pendingPerm`, `activeTool`, `toolCount`, `startedMs`, `updatedMs`, `costUsd`, `hasCost`, `contextUsed`, `contextSize`, `quotaWindows`, `pendingPermTitle`, and optional incremental `deltaKind`/`delta`) |
