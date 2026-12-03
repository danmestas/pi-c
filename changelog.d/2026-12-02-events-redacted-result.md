- A PostToolUse hook's replaced result now reaches the run's live events too, for the tools a
  PostToolUse hook matches: `tool_execution_end` waits for the submission's PostToolUse hooks and
  carries the text a `hookSpecificOutput.updatedToolOutput` replaced it with (and no images the
  replacement dropped), the call's `entry_appended` event is held with it, and, since a stream cannot
  wait for a hook, `tool_execution_update` is not sent for those tools, nested codemode calls
  included, so the terminal, RPC and ACP clients show their output once, at the end. When the hooks
  did not finish, the end is sent as `[output withheld: …]`, never the raw text. Tools no hook
  matches stream and end as before. `pic attach` and the phone read the journal and can still see
  the original result until the hooks replace it.
