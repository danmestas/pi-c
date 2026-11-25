# Tools

A reply can call the tools a request offers (`--tools`, setting `defaultTools`; see [the command
line reference](../reference/cli.md)). How each call is journaled is in
[durability](../dev/durability.md). Beside Pi's tools, `send_message` lets a conversation message
another ([peers](peers.md)), and `wake` lets the model start a monitor, or a loop or a goal once you
agree, and end a goal ([loops](loops.md)).

## Parallel tool calls

The tool calls of one reply run at the same time, as in Pi (its `toolExecution` "parallel", the
default). Each call's PreToolUse hooks run first, one call after another in call order; then the
calls run together, each in a process forked from pic, and each is journaled as a lone call is:
intent, started, result, every step its own short transaction. Results commit as calls finish, but
reach the transcript (and the model) in call order. `tool_execution_start` comes for every call
before any runs; `tool_execution_update` and `tool_execution_end` come as each call goes. A crash
mid-batch is recovered per call: a started command becomes unknown and is never run again, a started
read, write or edit runs again, and a finished call keeps its one result. Esc, Ctrl-C and the RPC
`abort` abort every running call. Calls on the same file wait for each other in call order when
either changes it (Pi queues only edits and writes to one file; pic also keeps a read of that file
in its place). `pic settings toolExecution sequential` (or Tool execution in `/settings`) runs the
calls one by one instead. A [codemode](codemode.md) script's calls run the same way.

## Search ignores nothing

`grep`, `find` and the file lists behind `@` completion and file pickers (the RPC command
`list_files`) return files that `.gitignore`, `.ignore`, `.fdignore`, `.zitignore`, `.fslignore` and
the `ignore-glob` settings list. Those files keep files out of commits; they do not keep them out
of what the agent can look at, so the tools' descriptions no longer say "Respects .gitignore".
Version-control folders (`.git`, `.zit`, `_FOSSIL_`, `.fslckout`) are not project files and stay
out. Pi's limits and result text are unchanged.

To keep something from the agent, list it in a `.picignore`: gitignore syntax, in any folder, and a
nested one covers only its own folder. It is read by `grep`, `find` and `list_files`, and nothing is
left out unless one says so. The same rule will apply to full-text search. [Differences from Pi](differences-from-pi.md) lists
this.

## A file another conversation changed

When [several pics work in one project](sessions.md#several-pics-in-one-project), two conversations
can change the same file. pic does not merge. It knows from the journal which conversation edited
or wrote which file, and tells the agent when it meets another's change: one made while this pic
was running the request, after this conversation last read, edited or wrote the file.

- **`edit`** that cannot find its text, or finds it more than once, in such a file: Pi's error,
  then `PATH was changed by another pic conversation (ID) after this one last read it`, and the file
  as `read` would return it, so the agent can redo the edit. An edit whose text still matches is
  applied as usual.
- **`write`** to such a file is not performed the first time: the result is an error that says the
  same and shows the file. Having been shown it, the agent's next write to that file goes through.

Changes made by commands (`bash`) are not tracked, nor are changes made while this conversation
was idle. With one pic at a time none of this happens, forks included, and the tools behave as
Pi's.
