# Hook events

The Claude Code hook events pic fires. How hooks are configured and what their output does is in
[hooks](../manual/hooks.md).

| Event | When | Can block |
|---|---|---|
| `SessionStart` | a conversation opens; output becomes context | no |
| `UserPromptSubmit` | before a message is sent; output becomes context; its input's `origin` is `user`, or who sent it (`session:JOURNAL/CONVERSATION` for another conversation, `cli`, `attach`, `remote:DEVICE`; a phone's prompt arrives with its skill or template already expanded) | yes |
| `PreToolUse` | before a tool call; `permissionDecision` or exit 2 denies it, as does a required hook that does not finish | yes |
| `PostToolUse` | after a tool call, and as `Bash` after a `!` or `pic bash` command; output becomes context; a required hook that does not finish withholds the output | yes |
| `PreCompact` | before a compaction; output becomes context | no |
| `PreRequest` | before a reply request; answered by pic's compaction component, which may compact first; no command hook runs | no |
| `Stop` | when a reply ends with no tool calls | yes |
| `StopPolicy` | when a request ends in a conversation with a goal, after `Stop` and its check (`GoalCheck`); answered by pic's goal component: done, continue or needs you; no command hook runs ([goals](../manual/loops.md#goals)) | no |
| `SessionEnd` | when a conversation closes | no |
| `SubagentStart` | before a subagent starts; matcher matches harness or role name; exit 2 or `decision: "block"` prevents spawning | yes |
| `SubagentStop` | after a subagent finishes, stops or fails; matcher matches harness or role name | no |

A PreToolUse answer may also rewrite the call it allows (`hookSpecificOutput.updatedInput`), and a
PostToolUse answer may replace the result the model sees (`hookSpecificOutput.updatedToolOutput`);
[hooks](../manual/hooks.md) says what pic does with each.
