# Command line

Every command and flag pic accepts. `pic --help` prints a short synopsis; this file is the full list.
How each mode behaves is in the manual topics (`pic help` lists them).

## Flags

| Flag | Argument | Used with | What it does |
|---|---|---|---|
| `--workspace` | DIR | any command | the workspace (default: the current directory); `import --claude` takes it too |
| `--db` | PATH | any command | the journal (default `WORKSPACE/.pic/journal.sqlite`) |
| `--model` | MODEL | any command | the model, as `provider/id`; in the terminal interface a bare word that names no listed model is matched as `/model` does |
| `--models` | PATTERNS | `tui`, `--mode rpc`, `scoped-models` | comma-separated (or repeatable) model patterns for Ctrl+P cycling for this run, without changing the saved scope |
| `--list-models` | [FILTER] | | list available models (optionally filtered by substring or glob) and exit 0 |
| `--thinking` | LEVEL | any command | off, minimal, low, medium, high, xhigh, max; the model's supported ones |
| `--exec-timeout` | SECONDS | any command | the bash tool's default timeout (600) |
| `--tools`, `-t` | LIST | any command | only these tools, or `+name`/`-name` entries that change the default set (Pi's four, send_message, wake, web_fetch and web_search) |
| `--exclude-tools`, `-xt` | LIST | any command | leave these tools out |
| `--no-tools`, `-nt` | | any command | no tools |
| `--no-builtin-tools`, `-nbt` | | any command | no built-in tools |
| `--no-mcp` | | any command | no [MCP server](../manual/mcp.md)'s tools or resources this run |
| `--no-skills`, `-ns` | | any command | disable skill discovery for this run (`--skill` paths still load) |
| `--skill` | PATH | any command | add a skill file or directory for this run (repeatable; works with `--no-skills`) |
| `--no-prompt-templates`, `-np` | | any command | disable prompt template discovery for this run (`--prompt-template` paths still load) |
| `--prompt-template` | PATH | any command | add a prompt template file or directory for this run (repeatable; works with `--no-prompt-templates`) |
| `--no-context-files`, `-nc` | | any command | disable `AGENTS.md` and `CLAUDE.md` discovery for this run |
| `--no-themes` | | `tui` | disable custom theme file discovery for this run (built-in themes only) |
| `--approve`, `-a` | | any command | trust the workspace for this run only, without changing saved trust |
| `--no-approve`, `-na` | | any command | treat the workspace as untrusted for this run only, without changing saved trust |
| `--offline` | | any command | enable offline mode for this run (same as `PI_OFFLINE=1`), without changing the `offline` setting |
| `--verbose` | | `tui` | force showing startup details (overrides `quietStartup`) |
| `--mcp-config` | FILE or JSON | any command | as Claude Code's: MCP servers (an `mcpServers` object) for this run beside yours; repeatable ([MCP servers](../manual/mcp.md#for-one-run)) |
| `--strict-mcp-config` | | any command | only `--mcp-config`'s MCP servers this run, not yours nor a project's |
| `--tui-mode` | MODE | `tui` | fullscreen (the default) or regular; setting `tuiMode` |
| `--harness` | NAME | `tui` | launch the terminal interface directly in Portal Mode on the saved ACP harness NAME (or `pic`) |
| `--portal` | ID | `tui` | launch the terminal interface directly in Portal Mode and resume the existing portal ID |
| `--theme`, `--use-theme` | NAME | `tui` | the colour theme for this run; setting `theme` |
| `--json` | | `ask`, `run`, `bash`, `rewind`, listings | Pi's JSON events on stdout, or JSON output for a listing |
| `--stream` | | `ask`, `run` | stream the reply even when stdout is piped |
| `--commands` | | `ask`, `run` with `--json` | Pi's RPC command lines on stdin steer the running request |
| `--context-window` | TOKENS | any command | compact past this minus 16384; default: the model's, 0 never |
| `--lapse` | on, off | any command | lapse compaction (`PIC_LAPSE`, setting `lapseCompaction`) |
| `--lapse-seconds` | N | any command | the cache lifetime lapse compaction assumes (`PIC_LAPSE_SECONDS`) |
| `--lapse-floor` | TOKENS | any command | the context below which lapse compaction waits (`PIC_LAPSE_FLOOR`) |
| `--now` | | `compact` | summarize the conversation now instead of before its next request (Pi's `/compact`) |
| `--permission-mode` | MODE | `tui`, `-p`, `ask`, `--mode rpc`, `acp` | the conversation's [permission mode](../manual/permissions.md) from its next message: `allow`, `ask-edits`, `ask-all` or `read-only` |
| `--trial` | LABEL | any command | a benchmark arm kept on each request admitted (`PIC_TRIAL`) |
| `--max-requests` | N | any command | stop a request before its (N+1)th reply request (`PIC_MAX_REQUESTS`) |
| `--print`, `-p` | [TEXT] | | Pi's print mode: one prompt, the answer on stdout |
| `--system-prompt` | TEXT or FILE | `-p`, `ask`, `chat`, `tui` | replaces the system prompt |
| `--append-system-prompt` | TEXT or FILE | `-p`, `ask`, `chat`, `tui` | adds to the system prompt (repeatable) |
| `--mode` | text, json, rpc | | text is the default; json is `-p --json`; rpc is Pi's RPC mode |
| `--resume`, `-r` | | `tui` | open the conversation picker at start (an error with `-p`) |
| `--session-id` | ID | `-p`, `ask`, `tui` | the conversation with exactly this ID, or a new one created with it |
| `--no-session` | | any command | keep nothing: a throwaway journal removed at exit |
| `--continue`, `-c` | | `-p`, `ask`, `tui`, `chat`, `bash`, `--mode rpc` | continue the latest conversation |
| `--session` | ID | `-p`, `ask`, `tui`, `chat`, `bash`, `submit`, `--mode rpc`, `loop` | continue that conversation |
| `--fork` | ID | `tui`, `-p`, `ask`, `--mode json`, `--mode rpc` | fork conversation `ID` and continue the new fork directly |
| `--name`, `-n` | NAME | `tui`, `-p`, `ask`, `--mode json`, `--mode rpc` | set the initial display name of the new or continued conversation |
| `--image` | PATH | `ask` | attach an image file (png, jpeg, gif, webp) after the text |
| `--unset` | KEY | `settings` | remove a setting |
| `--api-key` | | `auth login` | store an API key instead of signing in |
| `--passphrase-fd` | N | any command | read the credential store's passphrase from descriptor N, a line per ask, instead of the terminal |
| `--for` | PATTERN | `auth use` | make the choice a rule for the models PATTERN matches (`provider/id`, `*` any part) |
| `--as` | LABEL | `auth login`, `login`, `auth import` | store the key as one of the provider's extra keys, named LABEL |
| `--force` | | `auth import`, `login`, `auth login` | `auth import`: seal a variable that is not the provider's own (nor a variant such as `ANTHROPIC_API_KEY_2`); the others: save a key that looks like a web address or a file path |
| `--yes` | | `auth reset` | forget the credential store without asking (needed with no terminal) |
| `--no-browser` | | `auth login` | print the sign-in address and take the pasted redirect; open no browser |
| `--all` | | `models`, `ps`, `loop`, `tree` | every model, not only those with a key; finished processes too; ended loops too; with `tree --json`, every entry with its kind for filtering |
| `--refresh` | | `models`, `auth status` | `models`: fetch the model catalog now; `auth status`: check the keys not checked in ten minutes, never asking for the passphrase |
| `--check` | CMD, or none | `goal`, `auth status` | `goal`: the command that exits 0 once the goal is met, run after each round; `auth status`: first ask each provider's free check about every key, all at once |
| `--rounds` | N | `goal` | the most rounds before the goal needs you (default 50) |
| `--active` | | `auth status` | with `--check` or `--refresh`: only the key each provider uses |
| `--default` | NAME | `models` | save the default model (setting `defaultModel`) |
| `--last` | NAME | `models` | save NAME as your last choice, as picking a model in the terminal interface does |
| `--thinking-default` | LEVEL | `models` | save the default thinking level (setting `defaultThinkingLevel`) |
| `--no-context` | | `bash` | journal the command without sending it to the model (`!!`) |
| `--at` | ENTRY | `fork` | fork after this entry |
| `--summarize` | | `fork` | start the new conversation with a summary of the branch left behind |
| `--instructions` | TEXT | `fork --summarize` | what the summary should focus on |
| `--to` | ENTRY | `rewind` | rewind to before this user message |
| `--files` | | `rewind` | restore only the files |
| `--conversation` | | `rewind` | restore only the conversation |
| `--force-partial` | | `rewind` | restore the files that can be, past the ones refused |
| `--undo` | | `rewind` | put back the files the latest rewind changed |
| `--script` | FILE | `run`, `fork --summarize` | a scripted provider, for tests |
| `--provider-script` | FILE | `acp` | a scripted provider for `pic acp`, for tests |
| `--api-url` | URL | `run`, `fork --summarize` | the provider's endpoint |
| `--provider-url` | URL | `acp` | override the provider's endpoint URL for `pic acp` |
| `--provider` | NAME | any command (with `--model` or `--list-models`), `run` | provider name for `--model ID` (`NAME/ID`), provider filter for `--list-models`, or the provider `run` uses |
| `--html` | ID | `export` | a conversation as one self-contained HTML page |
| `--pi` | [DIR or -] | `export` | conversations as Pi session lines |
| `--since` | ENTRY | `export` | finished entries after ENTRY |
| `--claude` | PATH | `import` | a Claude Code transcript as a new conversation |
| `--until` | UUID | `import --claude` | stop before this record |
| `--count` | | `import --claude` | also count pic's first request on it by the provider's counter |
| `--clear` | | `scoped-models`, `auth use --for` | cycle every model again; remove the rule |
| `--set` | PATTERN... | `scoped-models` | the models Ctrl+P cycles |
| `--where` | | `share` | where `/share` goes now: `gist`, or `artifacts` and the publisher's address |
| `--to` | URL | `share` | verify the configured publisher's origin matches `URL` before sending |
| `--yes` | | `share` | send without the y/N prompt |
| `--list` | | `bug`, `rewind` | the bug reports kept; a conversation's messages to rewind to |
| `--by-trial` | | `usage` | requests, tokens and cost by trial label, and verdicts passed and failed once there are any |
| `--by-tool` | | `usage` | each tool's calls and failures, and the tokens and cost of the requests that called it |
| `--done` | | `monitor` | wake the conversation once, when the command exits, with its status and last output |
| `--restart` | | `monitor` | run the command again when it was killed without exiting (it is safe to run twice) |
| `--by-wake` | | `usage` | each loop's runs, the requests they made, and their tokens and cost |
| `--dry-run` | | `prune` | report what would be dropped |
| `--kill` | ID or `--all` | `ps` | stop a process pic started, by process group |
| `--key` | KEY, LABEL | `send`; any other command | `send`: the message's idempotency key (default: a random one), the same key and command again being one message; before a command: the provider the model resolves to uses its key LABEL for this run (`pic auth use P LABEL --for PATTERN` keeps a key for a family of models), and a key it does not have is an error |
| `--api` | API | `endpoints add` | the endpoint's wire API: `openai-completions` (default), `anthropic-messages` or `openai-responses` |
| `--basic` | | `endpoints add` | read a user and a password (echo off, or two lines of stdin) and seal them for HTTP Basic, instead of a bearer key |
| `--ca` | PATH | `endpoints add` | pin this endpoint's TLS trust anchors to the PEM certificate file at PATH (no fallback to system CAs; `none` clears a saved pin) |
| `--mgmt-key` | none, or no value | `endpoints add` | loopback endpoints only (`127.0.0.1`, `localhost`, `[::1]`): read a CLIProxyAPI management key (echo off, or a line of stdin) and seal it for read-only account inspection (`none` clears it) |
| `--hold-key-failures` | | `ask`, `run` | a reply refused for its key leaves the request unfinished instead of failed (the terminal interface's swap prompt) |
| `--expires` | SECONDS | `send` | not delivered after this (default 600 for steer and abort, 86400 for follow_up; at most 604800) |
| `--expires` | DATE, Nd, never | `auth login --api-key`, `auth import` | record when the key expires ([expiry](../manual/named-keys.md#expiry)) |
| `--command` | COMMAND | `auth login` | the key is what COMMAND prints, run when a request needs it ([keys from a command](../manual/named-keys.md#keys-from-a-command)) |
| `--expiring` | DAYS | `auth status` | exit 1 when a key in use expires within DAYS |
| `--period` | monthly, total | `auth budget` | whether the local spend cap counts the current UTC month (`monthly`, default) or all recorded spend (`total`) |
| `--wait` | | `send` | wait until the message is delivered, refused or expired, and print its response line |
| `--from` | ENTRY | `attach` | show what came after this entry (0: the whole conversation; default: from the latest request) |
| `--format` | json, text | `attach` | Pi's JSON events (the default), or short lines for a person |
| `-i` | | `attach` | each line of stdin is a steer while a request runs, else starts one (as `ask --session`), as does Pi's `prompt` command; `/abort` aborts |
| `--no-follow` | | `attach` | print what is committed, then exit |
| `--link` | | `rc` | print the phone page's address for the conversation alone |
| `--ssh` | | `rc` | print the ssh command and its checks instead of the phone's address |
| `--queue` | | `agents steer` | append the message to the subagent's FIFO queue without cancelling its current turn |
| `--interrupt` | | `agents steer` | cancel the subagent's running turn and run the message immediately (default) |
| `--cancel` | | `agents stop` | cancel the current turn and keep the subagent session idle and steerable |
| `--always` | | `agents allow` | approve the pending subagent permission request with `allow_always` |
| `--help`, `-h` | | | print the usage text below |
| `--version`, `-v` | | | print the version: the date of the newest change, `pic 2026-11-23` |

## Commands

Options go before the command: `pic [options] COMMAND`. With no command, pic opens the terminal
interface in a terminal.

### Conversations

- `pic ask [-c | --session ID] [--image PATH]... TEXT`: run TEXT in the workspace (default: the
  current directory) and print the answer, in a new conversation, the latest (`-c`) or that one
  (`--session`). `--image` attaches an image file (png, jpeg, gif, webp) after the text. The journal
  defaults to `WORKSPACE/.pic/journal.sqlite`.
- `pic -p [TEXT] [@FILE]... [TEXT]...` (or `--print`): Pi's print mode, one prompt and its answer.
  Piped stdin comes first in the prompt, then the @files (text as `<file name="PATH">`, images
  attached), then the first TEXT; each further TEXT continues the conversation. `-c` or
  `--continue` joins the latest conversation, `--session ID` that one; an unknown ID is an error.
  `--` ends the options: what follows is TEXT and @FILE, even with a leading `-` or `@`.
- `pic tui [-c | --session ID]`: the terminal interface (plain `pic` in a terminal). `-c` continues
  the latest conversation (the first in `pic sessions`), `--session` that one.
- `pic chat [-c | --session ID]`: a plain line prompt for one conversation.
- `pic --mode rpc [-c | --continue | --session ID]`: Pi's RPC mode. Pi's JSONL commands on stdin
  (prompt, steer, follow_up, abort, compact, bash, fork, get_state and the rest), responses and Pi's
  events on stdout. The journal is held only while a command, request, compaction or bash runs.
- `pic bash [--no-context] [-c | --session ID] COMMAND`: run COMMAND in the workspace and journal it
  as Pi's bashExecution message (what `!COMMAND` does in the terminal). It reaches the model with the
  conversation's next request, unless `--no-context` (`!!`). pic exits with the command's status.
  With `--json`: `bash_execution_update` events and Pi's bash response (output, exitCode, cancelled,
  truncated, conversation).
- `pic compact [ID [INSTRUCTIONS]]`: summarize the conversation before its next request;
  `pic compact --now [ID [INSTRUCTIONS]]` summarizes it now (Pi's `/compact`).

### Another process's conversation

See [remote control](../manual/remote-control.md). None of these takes a conversation's lease; each
works beside the pic that runs it, the terminal included.

- `pic send [--session ID] [--key KEY] [--expires SECONDS] [--wait] prompt|steer|follow_up|abort
  [TEXT]`: a message for the conversation (default: the latest) from outside the process running
  it. `pic send ... '{"type":"steer","message":"..."}'` sends one Pi RPC command line instead. It
  prints the message's state and key (`pending KEY`); the pic running a request there delivers it at
  once, as if it had come on that process's stdin. A message to a conversation with no running
  request waits until a request runs there, or expires; a prompt that waits runs after that
  request.
- `pic loop [--session ID] [EVERY] PROMPT`: a loop ([loops](../manual/loops.md)): PROMPT now, then
  every EVERY (`90s`, `5m`, `1h30m`, `1d`; at least a minute; 10 minutes when not given), in that
  conversation or a new one, for 7 days. `pic loop [--session ID] [--all] [--json]` lists them;
  `pic loop pause|resume|stop ID` acts on one (`L1`), and `pic loop approve|decline ID` answers one
  the model asked for; `pic loop fire` fires what is due now and
  starts its requests, as an open terminal and `pic remote` do on their own.
- `pic answer [--json]`: the questions conversations here wait on a person for
  ([questions](../manual/questions.md)), one a line: id, conversation, kind, title and options.
  `pic answer ID VALUE` answers one; VALUE is `true`, `false`, one of the labels, or text. A
  question answered already is refused with the answer that stands, and one that expired says so.
- `pic monitor [--session ID] [--done] [--restart] COMMAND`: a monitor
  ([monitors](../manual/loops.md#monitors)): COMMAND runs in the workspace, detached, and each new
  line it prints wakes the conversation (`--done`: once, when it exits). `pic loop` lists monitors
  with the loops, and `pic loop stop M2` stops one and its command.
- `pic goal [--session ID] [--check CMD] [--rounds N] CONDITION`: a goal
  ([goals](../manual/loops.md#goals)): rounds of requests until CONDITION is true, checked by CMD
  after each (exit 0 ends it), or, without one, until the model says it is met. `pic loop` lists it;
  `pic loop pause|resume|stop G3` acts on it.
- `pic attach [--session ID | -c] [--from ENTRY | --from end] [--format json|text] [-i] [--no-follow]`: the
  conversation's events (Pi's JSON lines, with each entry's `seq`), rebuilt from the journal, then
  followed as they are committed, with the text of a reply as it streams (JSON only). `-i` sends
  each line typed as a steer while a request runs, and starts a request with it (a `pic ask
  --session` child, which takes the lease) when none does; `/abort` aborts. `--from end`: only what
  is committed from now on, starting with `agent_start` when a request is running.

- `pic remote-control [--session ID] [--ssh | --link]` (or `pic rc`): what `/remote-control` shows,
  on stdout: the phone page's address for the conversation (default: the latest) and its QR code
  (white on black on a terminal, dark on the page when piped), and whether `pic remote` runs; or
  that no phone is paired. `--link`: the address alone (exit 1 with no phone paired). `--ssh`: the
  `ssh://` address, what to run once logged in, the whole ssh command, and whether Remote Login and
  Tailscale are on, as text.

- `pic remote`: serve every paired phone through the relay, in the foreground, until Ctrl-C. Opens
  the credential store at every start: with no prompt when its key is in the Keychain or the key
  file, else asking for the passphrase on the terminal; one runs per user.
- `pic remote pair`: show a QR code and address (good once, for ten minutes), then ask `Pair "NAME"?
  It should show 333 054.` when the phone answers: `y` pairs, any other key does not; the digits
  must match the phone's.
- `pic remote devices [--json]`: the paired phones (id, name, paired, last seen) and whether `pic
  remote` is running.
- `pic remote status [--verbose | --json]`: whether `pic remote` runs, whether it is connected,
  reconnecting (the attempt, the next try, the last error) or stalled, when it last heard from the
  relay, how many phones are paired, whether it starts at login, and whether it runs an older pic
  than the one installed (`stale`). `--verbose` adds the pid, the relay address, when the stream
  opened ("stream open since HH:MM:SS", local time), how many times the relay recycled the stream
  (`recycles`), and how long ago a message came ("last record M s ago" or "no record yet"); `--json`
  prints all fields (`streamOpenedAt`, `heardAt` and `recordAt` in UTC). No passphrase.
- `pic remote stop`: stop the running `pic remote` (one started by `/rc` too), waiting up to 10 s.
- `pic remote restart`: have the running `pic remote` start again as the pic installed now, once it
  has finished what it is doing, waiting up to 30 s.
- `pic remote install`: start `pic remote` whenever you log in (launchd on macOS, a systemd user unit
  on Linux, else an `@reboot` line in your crontab), and now where the system can. The credential
  store's key must be in the Keychain or the key file.
- `pic remote uninstall`: stop starting `pic remote` at login, and stop the one the system started.
- `pic remote unpair ID`: unpair the phone whose id starts with ID (at least 4 hex characters, from
  `devices`). No passphrase; a running `pic remote` drops it within a second.
- `pic remote unpair --all`: unpair every phone, keeping pic's remote keys and the mailbox.
- `pic remote reset`: stop a running `pic remote`, unpair every phone and delete pic's remote keys and
  the mailbox at the relay.

See [remote control](../manual/remote-control.md) for the relay.

### Sessions and export

- `pic sessions [--json | --all [--json]]`, `pic log [--json] [ID]`, `pic name ID NAME`, `pic fork ID [--at ENTRY]`.
  `--all`: the conversations of every workspace pic has opened, with the workspace first; with
  `--json`, one `{workspace, id, name, updatedMs, requests, first, running}` object per line.
  `pic sessions` shows each conversation's id, time, requests, the model its last request used, its
  title, and `(last request failed)` when it did (`pic log ID` says why). `--json` adds `title`,
  and the conversation's own `model`, `credential` (`provider:label`) and `thinking`, which going
  on with it uses ([a conversation keeps its own](../manual/models.md#a-conversation-keeps-its-own)).
- `pic sessions prompts --json`: what was typed in this workspace's conversations (not `!` commands
  or a phone's), the last 200 as `{"text"}` lines, oldest first; the terminal's Up and Ctrl+R in a new
  conversation.
- `pic archive ID|NAME...`, `pic unarchive ID|NAME...`, `pic sessions archived [--json]`: archive
  conversations (out of `pic sessions`, `/resume` and a phone's list until unarchived or sent a
  message), bring them back, or list the archived ones; `--json` rows carry `archived`
  ([archiving](../manual/sessions.md#archiving)).
- `pic sessions delete ID|NAME...`, `pic sessions restore [ID|NAME]`, `pic sessions trash [--json]`,
  `pic sessions empty-trash`: delete conversations (by id, id prefix or name), bring back one (by
  default the one deleted last), list the deleted ones, or purge them for good now
  ([deleting](../manual/sessions.md#deleting)). Deleting a running one is refused, exit 1.
- `pic tree --json [ID]`: the requests of ID's conversation tree, branches included.
- `pic rewind [ID] --list`, `pic rewind [ID] --to ENTRY [--files | --conversation]
  [--force-partial] [--json]`, `pic rewind [ID] --undo`: back to before a message, restoring the
  conversation, the files write and edit changed, or both ([rewind](../manual/rewind.md)). Exits 3,
  having done nothing, when a file is refused and `--force-partial` is not given.
- `pic fork ID --at ENTRY --summarize [--instructions TEXT] [--script FILE | --api-url URL]`: Pi's
  `/tree` with a summary: a new conversation from ENTRY, with a summary of what ID leaves behind.
- `pic export --html ID [PATH | -]`: a conversation as one self-contained HTML page (default `-`).
- `pic export [--since ENTRY]`: finished entries as JSON lines.
- `pic export --pi [DIR | -]`: conversations as Pi session lines, as rows in `~/.pic/pic.sqlite` (for
  ctx; ask, chat and the terminal write them after each request unless `PIC_PI_EXPORT=0`), and
  `~/.pic/sessions` files only with `piSessionFiles=1`. DIR writes files there, `-` to stdout.
- `pic import PATH | -`: a Pi v3 session JSONL as a new conversation (messages, images, thinking,
  tool calls and results, compactions, branch summaries, usage and branches).
- `pic import --claude PATH [--until UUID] [--workspace DIR] [--count]`: a Claude Code transcript as a
  new conversation in its cwd's workspace (or DIR), its main thread before the record UUID. It prints
  the id, counts, pic's estimate of the next request's context and the transcript's own at the cut.
  `--count` also counts pic's first request on it (system prompt, tools, messages) by the provider's
  counter.

### Models, keys and settings

- `pic models [--json] [--all] [--refresh]`: models from Pi's catalog (and models.json) whose
  provider has a key; `--all` every one. `--json` rows carry `key`: none, unknown, ok, refused,
  no credit, limited, signed in or ChatGPT plan, and the key the model uses: `credential`
  (`provider:label`), `bound_by` (`rule` or `provider`) and the `rule`'s pattern.
  `pic models --default NAME` and `pic models --thinking-default LEVEL` save the defaults. `pic models use NAME [--key LABEL]
  [--json]` saves NAME as the default and, with `--key`, LABEL as its provider's key; `--json`:
  `model`, `credential`, `changed`.
- `pic profiles [list] [--json]`, `pic profiles set NAME --model MODEL [--key LABEL]
  [--thinking LEVEL] [--json]`, `pic profiles remove NAME [--json]`: a name for a model, one of its
  provider's keys and a thinking level, taken by `--model NAME` and `/model NAME`
  ([profiles](../manual/models.md#profiles)).
- `pic scoped-models [--clear | --set PATTERN...]`: the models Ctrl+P cycles.
- `pic endpoints [list] [--json]`, `pic endpoints add NAME URL [--api API] [--key | --basic] [--ca PATH]
  [--mgmt-key [none]]`, `pic endpoints remove NAME`, `pic endpoints refresh [NAME]`: saved model
  servers and proxies, whose models are listed as `NAME/MODEL`
  ([saved endpoints](../manual/models.md#saved-endpoints)). `--api` chooses the default wire API
  (`openai-completions`, `anthropic-messages` or `openai-responses`, default `openai-completions`);
  models advertising `valet_apis` or `apis` in `GET /models` route per model automatically. `add`
  fetches the model list; `--key` reads a key (echo off, or a line of stdin) and seals it under
  NAME; `--basic` reads a user and a password the same way (two lines of stdin) and seals them for
  HTTP Basic; `--ca PATH` pins TLS trust for that endpoint alone to the PEM file at PATH (omitting
  `--ca` on the same URL keeps the saved pin; `--ca none` clears it); `--mgmt-key` (loopback hosts
  only) reads a CLIProxyAPI management key from the prompt or stdin and seals it (`--mgmt-key none`
  clears it); a failed `refresh` keeps the list and exits 1.
- `pic mcp add NAME URL | NAME --url URL | NAME -- COMMAND [ARGS...]`, with `--transport`/`-t`
  http or stdio, `--header`/`-H` "Name: value" or Name=value, `--env`/`-e` NAME=value, `--cwd DIR`,
  `--bearer-token-env-var NAME`, `--timeout SECONDS`, `--description TEXT`, `--exposure MODE` (`direct`, `deferred`, `codemode` or `hidden`),
  `--oauth-client-id ID`, `--oauth-client-secret SECRET`, `--oauth-callback-port PORT`,
  `--oauth-callback-url URL`, `--oauth-scope SCOPE`, `--oauth-client-name NAME`,
  `--oauth-auth-server-metadata-url URL`, `--scope`/`-s` user or local; `pic mcp add JSON` (an
  `mcpServers` snippet), `pic mcp add-json NAME JSON`: save an MCP server, sealing its headers,
  environment and OAuth client secret, and list its tools ([MCP servers](../manual/mcp.md)). `pic
  mcp login NAME [--no-browser] [--timeout S]` signs in to an OAuth-protected HTTP server and
  refreshes its tools; `pic mcp logout NAME` removes its stored OAuth tokens. `pic mcp list [--json]`
  connects to each and exits 1 when one is not connected (`--json` prints the saved list); `pic mcp get NAME`, `pic mcp remove
  NAME`, `pic mcp call SERVER TOOL [JSON]`; `pic mcp add-from-claude-desktop [NAME...]` adds Claude
  Desktop's servers (the named ones, or all), a name you have already taken getting `_1`; `pic mcp
  serve` offers pic's own tools to an MCP client over stdio.
- `pic harnesses [list [--json]]`, `pic harnesses add NAME -- COMMAND [ARGS...]`, `pic harnesses
  add NAME URL [--key | --basic] [--ca PATH]`, `pic harnesses test NAME`, `pic harnesses remove
  NAME`: saved local stdio and remote HTTP+SSE ACP harnesses ([ACP harnesses](../manual/harnesses.md)).
  Remote `--key` (Bearer) and `--basic` (HTTP Basic) read secrets with echo off or from stdin and
  seal them internally under `~/.pic/pic.sqlite`; `--ca PATH` pins TLS trust for that harness alone
  (`--ca none` clears it); `test` runs ACP `initialize` and records the agent metadata. `test pic`
  probes the built-in `pic acp` server when no custom `pic` row is saved.
- `pic acp [-C DIR] [--db PATH] [--model MODEL] [--thinking LEVEL] [--permission-mode MODE]
  [--provider-script FILE] [--provider-url URL] [--tools LIST] [--exclude-tools LIST] [--no-tools]
  [--no-builtin-tools] [--exec-timeout SECONDS]`: serve ACP v1 JSON-RPC 2.0 over stdio
  ([ACP harnesses](../manual/harnesses.md#serving-pic-over-acp)). `-C DIR` sets the default
  workspace directory. Supports `initialize`, `session/new` (including `_meta.systemPrompt` and
  `_meta.pic` fork/model/permission/db options), `session/load`, `session/resume`, `session/list`,
  `session/close`, `session/prompt`, `session/cancel`, and bidirectional `session/request_permission`.
- `pic agents [list] [--json]`, `pic agents inspect ID`, `pic agents steer ID MESSAGE`, `pic agents
  stop ID [--cancel]`, `pic agents allow ID [--always]`, `pic agents deny ID`: list, inspect,
  steer, stop, and decide pending permission requests for subagents in the workspace journal
  ([subagents](../manual/subagents.md)).
- `pic auth login PROVIDER [--api-key] [--as LABEL] [--no-browser] [--json]`: sign in with
  PROVIDER's subscription (OpenAI: Sign in with ChatGPT) in the browser, or store an API key with
  `--api-key` (and for a provider with no sign-in). `--as LABEL` stores another API key beside the provider's
  own. `--no-browser` prints the address and takes the pasted redirect instead of opening a browser.
  `--json` (an API key): `provider`, `label`, `kind`, `changed` (false when that key was stored
  already) and `active`.
  See [subscription sign-in](../manual/sign-in.md) and [several keys](../manual/named-keys.md).
- `pic auth use PROVIDER LABEL [--json]`: requests to PROVIDER use its key LABEL (`default`, a name
  given with `--as`, `env` for the variable, `file` for the models file's key) from now on.
  `--json`: `provider`, `label`, `changed`. `--for PATTERN` makes it a rule instead: only the models
  PATTERN matches (`anthropic/claude-opus-*`) use LABEL; `pic auth use PROVIDER --for PATTERN
  --clear` removes it. `--json`: `pattern`, `provider`, `label`, `changed`
  ([rules](../manual/named-keys.md#a-key-for-a-family-of-models)).
- `pic auth expires PROVIDER[:LABEL] DATE|Nd|never [--json]`: record when that key expires (a date is
  the end of that day, UTC); `--json`: `provider`, `label`, `expires_at`, `expiry_source`.
- `pic auth budget PROVIDER[:LABEL] AMOUNT|none [--period monthly|total] [--json]`: record or clear
  a local dollar spend cap for that key (also accepts `PROVIDER LABEL AMOUNT`); `--json`:
  `provider`, `label`, `amount`, `period` ([quotas and spend](../manual/named-keys.md#quotas-and-local-spend)).
- `pic auth login PROVIDER [--as LABEL] --command COMMAND`: store COMMAND, sealed, as the key: what it
  prints is the key, run when a request needs it ([keys from a command](../manual/named-keys.md#keys-from-a-command)).
- `pic auth import VAR [PROVIDER] [--as LABEL] [--force]`: seal the variable's value once, as the
  provider's own key or as LABEL; the provider is the one whose variable VAR is, or starts with
  (`ANTHROPIC_API_KEY_2`), unless named. Any other variable (`PATH`, a token for something else)
  needs `--force`.
- `pic auth logout PROVIDER[:LABEL] [--json]`: remove the stored sign-in or key, or the key LABEL.
  `--json`: `provider`, `label`, `removed`.
- `pic auth reset [--yes]`: forget the store's passphrase and every key, sign-in and paired phone
  sealed under it, keeping settings, sessions and trust; asks first (with no terminal, only with
  `--yes`). See [a forgotten passphrase](../manual/credentials.md#a-forgotten-passphrase).
  `pic auth [status] [--check | --refresh] [--active] [--expiring DAYS] [--json] [PROVIDER[:LABEL]]`:
  every key of every provider
  (stored, the variable, the models file's), the active one marked `*`, and what pic last learnt of
  each (`$4.12 left`, `valid, checked 2 min ago`, `out of credit since 14:02 (HTTP 402)`,
  `limited until 15:45`, `not used: a stored key wins`); never a value. `--check` first asks each
  provider's free check, all at once; `--refresh` does so only for keys not checked in ten minutes
  and never asks for the passphrase (a locked store's keys are skipped); `--active` narrows either to
  the key each provider uses; PROVIDER to one provider. `--json` prints RPC's `get_credentials`
  answer (with `--check`, `check_credentials`'s). See
  [free checks](../manual/named-keys.md#free-checks).
- `pic login PROVIDER [--as LABEL]`: store PROVIDER's API key (typed with echo off, or piped on stdin) in
  `~/.pic/pic.sqlite`, sealed under the store's key (in the Keychain, `~/.pic/master.key` or behind
  a passphrase; see [credentials](../manual/credentials.md#the-store)); on a terminal, a provider
  with a sign-in offers it first. A stored key is used
  before PROVIDER's variable (`ANTHROPIC_API_KEY` and the like); see
  [credentials](../manual/credentials.md#the-lookup-order).
- `pic auth rekey keychain|file|passphrase`: move the credential store's key to the Keychain (or
  keyring), `~/.pic/master.key` or a passphrase, sealing every stored row again in one step; on a
  new store, make it there.
- `pic logout PROVIDER[:LABEL]`: remove the stored key or sign-in, or the key LABEL. `pic keys
  [--json]`: the stored keys' names and dates, never values.
- `pic settings [--json | KEY [VALUE] | --unset KEY]`: the settings kept in `~/.pic/pic.sqlite`;
  see [settings](settings.md).
- `pic trust [yes | no]`: the workspace's trust.
- `pic share [--to URL] [--yes]`: publishes the HTML page on stdin to the artifact publisher (`artifactsUrl`, else
  `HTML_PUBLISHER_URL`; `--to` verifies that the configured publisher has the same origin and refuses otherwise)
  and prints its link. It asks `Send this page to ...? (y/N)` on
  the terminal and sends nothing unless you answer y; `--yes` skips the prompt (what `/share` passes after
  its own yes; [sharing](../manual/tui.md#sharing)). `pic share --where` prints where `/share` goes now, `gist`
  or `artifacts` and the publisher's address.
- `pic projects`: the projects kept in `~/.pic/pic.sqlite`: name, kind, state, remote.

### Prompts, skills, hooks and processes

- `pic prompts [--json]`: the prompt templates (`~/.pic/prompts`, and the trusted workspace's
  `.pic/prompts`). `/NAME ARGS` in a message sends the template with `$1`, `$@`, `${@:2}` and the
  like filled in.
- `pic skills [--json]`: the skills (`~/.pic/skills`, and the trusted workspace's `.pic/skills`;
  symlinks followed), listed in the system prompt. `/skill:NAME ARGS` in a message sends the skill's
  instructions and ARGS.
- `pic hooks`: the command hooks of `~/.pic/hooks.json` (and the trusted workspace's
  `.pic/hooks.json`), in Claude Code's shape and events. `pic dump` lists their runs.
  `pic hooks end REASON` fires SessionEnd for what `PIC_HOOK_OWNER` began.
- `pic ps [--all] [--json]`, `pic ps --kill ID | --all`: the processes pic started that are still
  running (hooks, bash and `!` commands, the terminal's request children). `--all` adds recent
  finished ones; `--kill` stops one (or all) by process group. Processes a hook script starts on its
  own are not tracked.

### Housekeeping

- `pic help [TOPIC]`: the manual and this reference, compiled in. `pic help` lists the topics.
- `pic usage --by-trial [--json]`: requests, tokens (cache reads and writes too) and cost by trial, and
  how many requests passed and failed the verify command once any has a verdict.
- `pic usage --by-tool [--json]`: per tool, its calls, its failures, and the requests that called it with their
  tokens and cost.
- `pic usage --lapse [--json]`: what lapse compaction saved, compacted lapses against held-out ones.
- `pic usage --lapse --all [--json]`: the same pooled over every workspace in `~/.pic/pic.sqlite`, with no
  `--db`. A workspace whose journal is missing, locked or not a pic journal is skipped and counted
  (`workspaces` and `skipped` with `--json`), never an error.
- `pic usage --by-wake [--json]`: per loop, its runs, the requests they made, and their tokens and cost.
- `pic prune [--dry-run]`: drop the bytes of images no request sends any more (compacted away) or
  older than `imageRetentionDays` (default 30, 0 never), and the saved file contents (for
  [rewind](../manual/rewind.md)) that no rewind or undo can reach. pic also prunes at open, hourly.
- `pic bug [--list | TEXT]`: a bug report kept in `~/.pic/pic.sqlite`, sent nowhere.
- `pic doctor [--json]`: update the workspace's journal when older pics keep it open: names each,
  stops the older pics in the way and migrates it; a journal a newer pic wrote is only reported. See
  [pic doctor](../manual/doctor.md).

- `pic update [--status] [--force] [--full]`: pull trunk into a source checkout, build the release binary, run
  a smoke set of the release tests (`--full`: all of them) and, only if all of it passed, install the binary over this pic. `--status` says
  what happened last. See [updates](../manual/updates.md).

### Internal commands

Used by the terminal interface, the tests and scripts; not meant to be typed.

- `pic submit KEY TEXT [--session ID | --new-session ID] [--images FILE]` and `pic cancel KEY`;
  `--images` is Pi's image content as a JSON array, from FILE or `-` for stdin.
- `pic run --script FILE`.
- `pic run [--session ID] [--provider anthropic] [--api-url URL]`: finish unfinished requests, each
  with the model and thinking level it was admitted with; `--session`: only that conversation's.
- `pic dump`, `pic check` and `pic result CALL_ID`.

### Options in detail

- `--tools`, `-t LIST`: a comma list of read, bash, edit, write, grep, find, ls, send_message,
  web_fetch, web_search: only these; `*` patterns work. A list of only `+name`/`-name` entries changes the
  default set instead: Pi's four, [peers](../manual/peers.md)' send_message (`-send_message` leaves
  it out), [web_fetch](../manual/tools.md#web-fetch) (`-web_fetch` leaves it out) and
  [web_search](../manual/tools.md#web-search) (`-web_search`). The
  `defaultTools` setting takes the same entries (default read,bash,edit,write,send_message; without
  send_message when `grapevine.sendMessage` is false).
- `--thinking LEVEL`: the model's supported levels only. Default: the setting
  `thinkingLevel:MODEL`, then `defaultThinkingLevel`, else medium.
- `--lapse on|off`: compact before a request when the conversation has been idle past the prompt
  cache's lifetime and its context is above the floor. `--lapse-seconds` defaults to the cache's
  lifetime (300, 3600 with `cacheRetention` long, OpenAI 86400); `--lapse-floor` to 100000. On
  by default.
- `--trial LABEL`: a benchmark arm (1-64 printable bytes) kept on each request admitted.
- `--max-requests N`: a request stops cleanly (`request_cap`) before its (N+1)th reply request,
  retries not counted; `pic ask -c` continues it.
- `--commands` (with `--json`, for ask and run): Pi's RPC command lines on stdin steer the running
  request: steer, follow_up, clear_queue, abort, set_steering_mode, set_follow_up_mode. Each is
  journaled as it arrives. While a request runs its process owns the journal, so this is the only
  way to steer it: there is no separate steer command.
