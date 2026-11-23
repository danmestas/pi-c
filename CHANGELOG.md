# Changelog

What changed in pic, newest first, one section per day (UTC). Add an entry
here with each landing; `/changelog` shows this file.

## 2026-11-23

- Over ssh a click on a link now copies it and lets your next Cmd-click (Ctrl-click on Linux) open it on your own computer, instead of only saying how; a click on a file link copies its path and says the file is on the remote machine.
- The mouse in fullscreen works with your terminal instead of against it. A click on a link opens it (over ssh pic says to Shift+Cmd-click instead); a right click hands the mouse to the terminal, so its menu, its own selection and Cmd-click work, until you press a key; `/mouse` or Alt+M turns capture off for the session and `pic settings mouse off` keeps it off. With the mouse off the wheel no longer walks through your prompt history. Copying uses wl-copy or xclip on Linux and works inside tmux, `TERM=dumb` draws inline, and Ctrl+Z and exit put the terminal's modes back (`reset` fixes a terminal left behind by `kill -9`).
- pic starts a new conversation on the model you last chose: a pick in the model picker, `/model NAME` or Ctrl+P is saved, so the next conversation, `pic ask` and `pic -p` start on it and the first line says "your last choice". `--model`, a phone and RPC `set_model` (unless it asks to `persist`) save nothing, Ctrl+S in the picker says it is already saved, and `rememberModel` false keeps a fixed default as before.
- In fullscreen, scrolling up shows a small ↓ button at the bottom right of the transcript instead of the "Jump to latest message" text: click it, or just type or press Enter, to get back to the latest message. On a Mac, which has no End key, Ctrl+Shift+Down does it too (Ctrl+Shift+Up goes to the top).
- pic stops asking for a passphrase: a new credential store keeps its key in your login Keychain (or keyring), or in `~/.pic/master.key` when there is none, so a copied database or backup still reveals nothing; `pic auth rekey keychain|file|passphrase` moves an existing store's key (and pic offers it once after you type a passphrase), and `--passphrase-fd` or `PIC_PASSPHRASE_COMMAND` give a passphrase without a terminal.
- Links are clickable in more terminals: pic now draws them everywhere except where the terminal is known not to (and inside tmux from 3.4), web addresses and file paths in replies and tool output become links too, a link to a file opens the file, a long address pic wraps stays one link, and in fullscreen a click on a link opens it. The `hyperlinks` setting turns them on or off.
- `/rc` works like Claude Code's `/remote-control`: with a phone paired it turns remote control on in one step and shows this conversation's link and a QR code of it for the phone (`c` copies the link), with no phone paired it goes straight to pairing, and the footer says `remote on` while it is connected. The ssh instructions moved to `/rc ssh` and `pic rc --ssh`, as text; `pic rc` prints the phone's link. `/rc` no longer says "connecting" for up to 15 seconds after it has connected, nor tells you to run `pic remote` after pairing when it is already running.
- With only an Anthropic key and no saved default, pic starts on Claude Sonnet 5.5 instead of Opus 5.5, which costs less; Alt+P and Ctrl+S pick and save another.
- Choosing a model is clearer. With no saved default, pic starts on a provider whose key worked and skips one that was refused, starts OpenRouter on the inexpensive DeepSeek V4.1 Flash instead of Kimi K2.7 Code, and says why on the first screen (and on stderr for `ask` and `-p`): "model … (OPENROUTER_API_KEY is set; Alt+P to change)". With no key at all, the first screen says how to get one. The model picker shows each model's price, marks no key, a refused key or a ChatGPT plan, lists models without a key once you type, puts exact and prefix matches first, says plainly when it saved your default, and says when the thinking level changes. After a refused key, Alt+P picks another model and Enter sends the same message to it. `pic sessions` shows the model each conversation used and marks failed ones, `pic help start` begins with how to use pic, and `pic --version` prints the version.
- Stored keys work in more places: `pic attach -i` asks for the passphrase once on its own terminal and starts requests with it; with no terminal at all a request now fails at once with one line saying how to use the environment variable instead (and saves nothing); RPC mode never prompts on the terminal behind the editor but sends `credential_locked` and takes an `unlock` command; and `pic auth reset` is the way out of a forgotten passphrase, keeping settings, sessions and trust. Stop during a retry wait now stops the retries, network errors no longer come out garbled ("read the reply: read the reply: rrupted"), and a sign-in whose early refresh hits a network blip keeps using its still-valid token.
- A phone paired through the relay shows the reply as it streams, and can get a notification on its lock screen when a request ends: the conversation's name and the reply's first line. Each phone chooses all requests or only its own, `remote.notify` (all, remote, off) limits it on the computer, and nothing is sent while the page is open on the phone.
- Requests work again on macOS 26: every provider failed with "the name lookup … gave no answer", because the lookup ran in a forked child that macOS now aborts; it runs in a thread instead.
- Nothing user-facing yet: pic can now encrypt and send a Web Push notification to a phone (VAPID and RFC 8291), for `pic remote` to use.
- Rewind now tidies up after itself: when it deletes a file a write created, it also removes the folders that write made if they are empty (never one that was there before, or one that holds anything else), and `pic prune` drops the saved file contents that no rewind or undo can reach any more.
- A terminal interface that is killed no longer leaves a `pic attach` behind: `pic attach` without `-i` now exits when the pipe or socket on its standard input closes, which also ends it when an ssh client disconnects.
- Remote control speaks the relay's final protocol: the phone's page names each workspace and lists one workspace's conversations, drops nothing it should keep after a reconnect (each sync's key comes back on every event), marks messages typed at the terminal as such, and a connection is taken for dead after 45 seconds of silence instead of 35.
- Remote control pairing is harder to interfere with: a phone that reconnects mid-pairing still pairs, a second phone scanning the same code cannot take the pairing over, a key pressed before `Pair "NAME"? [y/N]` is not taken as its answer, and the phone's name is shown quoted with control and bidi characters replaced; a phone that does not start a new session when asked is disconnected.

## 2026-11-22

- Hooks can rewrite a call and its result, as in Claude Code: a PreToolUse allow carrying `hookSpecificOutput.updatedInput` runs and journals the rewritten call, and a PostToolUse answer carrying `updatedToolOutput` replaces the result the model sees, so a gate can wrap a command and a redaction hook can withhold a secret.
- Pair a phone with `/rc` or `pic remote pair` and drive pic from it through a relay with `pic remote`: list your conversations, follow one, send a prompt, steer, follow up and stop. Everything is end-to-end encrypted; the relay at remote.zeitforge.app is by invitation. See `pic help remote-control`. The ssh QR code of `/rc` and `pic rc` now holds the Mac's Tailscale address, for a phone that does not use Tailscale's DNS. `/rc` turns remote control on, keeping it running after pic exits, and shows whether it is connected; `pic remote status` and `pic remote stop` do the same in a shell. The Mac and the phone drive a conversation at once, the phone's messages marked with its name; the phone can start a new conversation in any workspace; and `pic remote` reconnects on its own after sleep, a lost network or a relay restart, losing and repeating nothing.
- Check a key without spending anything: `pic auth status --check` asks every provider about every key at once and shows what comes back (`$4.12 left` for OpenRouter, a balance for DeepSeek, `valid, checked 2 min ago` for the rest, or that the key is refused). The terminal interface checks the key in use when it starts and the others when you open `/key`, in the background and at most once in ten minutes, never in print, JSON or RPC mode; see `pic help named-keys`.
- Nothing user-facing: pic now builds without warnings with gcc on Linux (glibc), as it already did with clang on macOS.
- `pic usage --by-tool [--json]` shows where a run's tool calls go: for each tool, its calls, its failures, and the tokens and cost of the requests that called it, next to `--by-trial`.
- SessionEnd hooks now run when pic is stopped (SIGTERM, or the terminal closing) after SessionStart has fired but before the first prompt is sent; before, a hook that set something up at SessionStart was never told the conversation ended.
- `--key` and the `set_credential` RPC command now say so when pic cannot keep the choice (more than 16 providers with a chosen key in one process) instead of reporting success and ignoring it.
- Nothing user-facing: each provider's wire format (Anthropic, OpenAI Chat and Responses, Gemini) is now a separate adapter that plugs into pic's core, so a new provider can be added without touching the core; requests, replies, prompt caching and costs are unchanged. Conversation exports made with `--script` now say `"api":"script"`.
- Keep several keys per provider and see which ones work: `pic auth login PROVIDER --api-key --as NAME` adds a named key, `pic auth use PROVIDER NAME` (or `/key`, Alt+K) picks the one in use, `--key NAME` picks one for a single run, and `pic auth import VAR` seals a variable's value once. pic now tells a dead key, an out-of-credit one and a rate limit apart in plain words, never retries them blindly, remembers each key's last state for `pic auth status` and the footer, and in the terminal interface stops with a prompt to switch key (showing the re-send cost), switch model, wait out a limit or log in again; it never switches keys on its own. See `pic help named-keys`.
- Nothing user-facing: the RPC server now hands model listing, prompt templates and skills to components through a command registry; every RPC command answers as before.
- Watch and steer a running conversation from another terminal, a script or a phone over ssh: `pic attach` follows it as it is saved (`--format text` for reading, `-i` to type into it: a steer while it runs, a new request when it is idle), and `pic send steer|follow_up|abort TEXT` messages it. Messages go through the journal, are delivered exactly once by the pic running the request, and expire if nothing runs; nothing listens on a port. `/remote-control` (or `/rc`, and `pic rc` in a shell) shows the ssh command and a QR code to scan from a phone, and whether Remote Login and Tailscale are on. See `pic help remote-control`.
- `make test-docs` now fails when a page under docs/ is not linked from docs/README.md, or when a provider or `pic` command is documented nowhere; the README and the manual now name Google Gemini and subscription sign-in, and the README says plainly that only hooks.json, keybindings.json and skills/ are files you write.
- A key or sign-in stored with `/login` or `pic auth login` now takes precedence over the provider's environment variable (such as an out-of-credit `ANTHROPIC_API_KEY` left in your shell), as in Pi; `pic auth status` and the `/login` list say which one is in use and when it hides a variable.
- Updated the bundled libfossil: global autosync and dont-push settings are now honored, a pull before commit, update or merge no longer pushes when autosync is not set, and a missing ssh command gets a hint (exit 127).
- The terminal interface no longer sometimes hangs or crashes instead of exiting when it is sent SIGTERM, SIGHUP or SIGQUIT as a reply finishes; with hooks, SessionEnd still runs. A crash no longer runs SessionEnd.
- Sign in with your ChatGPT subscription instead of an OpenAI API key: `pic auth login openai` (or `/login` in the terminal interface, which now lists every provider with what it uses, takes keys and the passphrase in masked fields, runs the sign-in in place with Esc to cancel, and also opens on your first message when no key is set) opens the browser, and the sign-in is stored sealed like a key and refreshed on its own; OpenRouter can sign in the same way. `pic auth status` and `pic auth logout` show and remove what is stored, and `--no-browser` lets you paste the address back when the browser is on another machine.
- `pic import --claude` now keeps the token counts Claude Code logged for each reply, so a resumed conversation's first trim after the cache expires uses real token counts instead of the four-characters-a-token estimate; they are not counted as spend in `pic usage`.
- A conversation trimmed after the prompt cache expired now keeps about 20000 tokens as the provider counts them, not by pic's four-characters-a-token estimate (which undercounts code, so trims kept up to half as much again), and only the first request after you send a message can trigger one: a slow tool call in the middle of a reply no longer trims the conversation again.
- New `/rewind` (also Esc twice on an empty editor, `pic rewind` and the RPC command `rewind`): go back to before an earlier message and restore the conversation, the files pic's write and edit tools changed after it, or both. Files changed since by you, a command or another conversation are never overwritten without asking, a rewind of files can be undone, and changes made by bash are not tracked. Set `doubleEscapeAction` to `tree` for Pi's Esc Esc.
- Running pic with a relative `--workspace` (such as `--workspace ws`) no longer overruns memory when a tool writes or edits a file.
- The skill list in the system prompt now has a budget, 1% of the model's context window at 4 characters a token (set `skillBudget` to change it, 0 for none): over it, descriptions past 1,536 characters are cut and the least used skills are listed by name only, with a warning at startup and on `/reload` (on stderr in print and JSON modes); no skill is dropped, and one is ranked by how recently and how often you load it with `/skill:NAME` or a read of its `SKILL.md`.
- The terminal interface asks the terminal for its background colour and picks the light theme in a light Ghostty or iTerm2 window (also over SSH, where `COLORFGBG` never arrives); when a reply is ready and you are in another window it rings the bell and asks for a desktop notification (`notifyWhenDone` turns that off); and terminal answers no longer leak into the editor as typed text or an Esc that cancels the request.
- Nothing user-facing yet: the design for letting one pic send steer, follow-up and abort messages to another running pic (docs/design/grapevine.md) is accepted.
- A conversation you come back to after the prompt cache has expired is now compacted without a summary request: pic keeps the newest 20000 tokens or so, drops the rest and lists the files it had read and changed, so the compaction itself is free; a SessionStart hook (such as ctx's brief) runs after it with source `compact`. Set `lapseMode` to `summary` for the previous behaviour; `pic usage --lapse` reports each mode separately.
- pic takes Pi's session flags: `-r`/`--resume` opens the conversation picker in the terminal, `--session-id ID` joins or creates the conversation with that ID, `--no-session` runs against a journal thrown away at exit, and `--mode json` and `--mode text` work as in Pi. The system prompt now tells the model it can run `pic help` to read pic's documentation.

## 2026-11-21

- Nothing user-facing: pic and the dev build are now compiled from the same generated single-file source as the source bundle (a clean build is about a third faster, a one-file rebuild a few seconds slower), and dev compiler errors and sanitizer traces still name the original src/FILE.c lines.
- pic now also ships as a source bundle: `make amalgamation` writes `pic-amalgamation-VERSION.tar.gz`, with pic's code as one `pic.c` beside the vendored SQLite, libfossil, zlib and BearSSL sources, built with a single `cc` line.
- Lapse compaction is on by default: a conversation above 100000 tokens that has sat idle past the prompt cache's lifetime is compacted before its next request, since the cache is cold anyway (in a replay of 28 real sessions this cost 38% less). One such lapse in ten is left uncompacted at random so `pic usage --lapse` can show what compaction actually saved; `lapseHoldout` sets the share.
- Nothing user-facing: every source file now has a recorded tier (core, bundled, client, data), and the docs test fails when core reaches for a component or a vendor name.
- A long CHANGELOG no longer stops pic from building (/changelog's text is compiled in chunks), and the parallel tools test no longer fails on a busy machine.
- The slash menu scrolls and counts "(selected/total)" as Pi's does; /resume shows forks under their parent conversation; an edit's diff in the transcript carries line numbers.
- `pic -p` now honours `-c`/`--continue` (the latest conversation) and `--session ID`, as Pi's print mode does; an unknown ID is an error instead of a new conversation.
- `pic help` lists the topics of pic's manual and reference, and `pic help TOPIC` prints one; `/help TOPIC` shows it in the terminal interface. The manual is compiled in, so it matches the binary you run.
- `pic --help` is a short synopsis; `pic help cli` lists every command and flag.
- Several pics can work in one project at once, each in its own conversation: ask a side question or read the live conversation while another pic runs. An edit or write that meets another conversation's change is told so, with the file's current text.

## 2026-11-20

- `/fork` with no argument opens a picker of your earlier messages, as Pi's does; `/reload` also re-reads skills; `/changelog` shows this file.
- `pic --help` lays out the keys and settings more clearly.
- `pic login`, `pic logout`, `pic keys`, `/login` and `/logout`: API keys are stored sealed under a passphrase.
- `pic --mode rpc`: Pi's JSONL RPC protocol with all 36 of its commands.
- Pi's themes (dark, light, custom JSON) and `keybindings.json` with Pi's actions; Mac-friendly defaults where Pi's keys are awkward.
- Compaction settings as Pi has them, and `/tree` can summarize the branch you leave.
- `pic export` keeps a branch summary with the conversation it starts.
- `--system-prompt`, `--append-system-prompt` and the tool flags apply to the terminal interface too.
- Ctrl+V pastes clipboard files, images and text in Pi's order.
- `pic import --claude` turns a Claude Code transcript into a conversation, attachments included; `--count` counts its first request.
- Print mode (`-p`), Pi's `grep`, `find` and `ls` tools, and tool selection (`--tools`, `--no-tools`, and the rest).
- `pic ps` lists the processes pic started, with `--kill`.
- Hooks (`hooks.json`, Claude Code compatible): SessionStart, UserPromptSubmit, PreToolUse, PostToolUse, PreCompact, Stop, SessionEnd.
- The terminal interface tells your messages from the AI's, as Pi does.
- Fullscreen mode is the default: scrollable transcript, mouse wheel, selection and copy; `--tui-mode regular` keeps the inline one.
- Projects and settings live in `~/.pic/pic.sqlite`; SessionEnd hooks survive SIGTERM.
- Skills and `@file` completion honour `.gitignore`, `.ignore`, `.fdignore`, `.zitignore` and Fossil ignore settings.
- Code blocks in replies are syntax-highlighted; `@file` completion in the editor.
- Steering keys, live tool output, a retry countdown and durable `!command`.
- Tests run in parallel (about 6 minutes down to 90 seconds).

## 2026-11-19

- Prompt caching on every provider; model prices and real costs; Google Gemini; images (`[image #N]`).
- Durable steering and follow-ups; skills; prompt templates.
- The rest of Pi's slash commands, a model picker, and Pi's model catalog.
- Thinking levels for every API.
- A terminal interface: plain `pic` in a terminal.
- Live events (Pi's JSON-mode events), Ctrl-C cancels the request, not pic.
- Conversations are also written as Pi session files and as rows for ctx.
- Compaction of long conversations with Pi's algorithm, for any model.
- Follow-up conversations, forks (`pic fork ID --at ENTRY`) and in-place instruction updates.
- Builds with gcc as well as clang; BSD 2-Clause license and README.

## 2026-11-18

- Providers beyond Anthropic (OpenAI Chat Completions and Responses, OpenRouter and compatibles), a model registry with `provider/model` names, and `models.json`.
- A durable agent loop: every request and reply is journaled; Pi's tools (read, write, edit, bash); context handling and benchmarks.
