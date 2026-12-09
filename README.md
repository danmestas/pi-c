```pikchr center
scale = 0.28
$u = 0.6
$t = $u/3
thickness = 0
margin = 0
P: line from (0, 0) then to (3*$u, 0) then to (3*$u, -2*$u) then to (2*$u, -2*$u) \
     then to (2*$u, -$u) then to ($u, -$u) then to ($u, -2*$u) then to (2*$u, -2*$u) \
     then to (2*$u, -3*$u) then to ($u, -3*$u) then to ($u, -4*$u) then to (0, -4*$u) \
     close fill 0x000000 color 0x000000 thickness 0.0001
I: box wid $u ht 2*$u fill 0x000000 color 0x000000 with .nw at (3*$u, -2*$u)
CV: box wid $t ht $t fill 0xc96d38 color 0xc96d38 with .w at (I.w.x, I.n.y/2)
CT: box wid 2*$t ht $t fill 0xc96d38 color 0xc96d38 with .sw at CV.ne
CB: box wid 2*$t ht $t fill 0xc96d38 color 0xc96d38 with .nw at CV.se
```

# pic

A durable coding agent in C.
pic does what the [Pi](https://github.com/earendil-works/pi) coding agent does (same tools, sessions, compaction, slash commands, JSON events and model catalog), and keeps every turn in a SQLite journal so a crash, a kill or a lost connection never loses work or runs a command twice.

- **Durable.** Each request, model reply and tool call is committed to `WORKSPACE/.pic/journal.sqlite` before and after it happens. A run that dies is picked up by the next `pic`; a command that may have run is reported as such, never silently re-run.
- **Any model.** Anthropic, OpenAI, Google Gemini, OpenRouter and any OpenAI-compatible server, by API key or [subscription sign-in](docs/manual/sign-in.md), with Pi's thinking levels; [the manual](docs/manual/models.md) lists them all. One conversation can move between providers.
- **One binary, no runtime.** C11, built with Make. Its only dependencies are vendored: SQLite with libfossil, zlib and BearSSL. It links libc, libm and pthread, nothing else.
- **State in SQLite.** pic's own state lives in the journal per workspace and in `~/.pic/pic.sqlite` (settings, the model catalog, trust decisions and the conversation lines that ctx archives). Only what you write yourself is a file: `~/.pic/hooks.json`, `keybindings.json` and `skills/`.

## Install

```sh
make pic           # build/pic/release/pic
make install-pic   # runs the test suite, then installs to ~/.local/bin/pic
```

The build uses `CC` (default `cc`); it is warning-clean under clang and gcc.

## Five-minute start

```sh
pic login anthropic              # or set ANTHROPIC_API_KEY, OPENAI_API_KEY, ...
pic                              # the terminal interface in the current directory
pic ask "fix the failing test"   # one request, the answer on stdout
pic -p "list the TODOs"          # Pi's print mode
pic tui -c                       # continue the latest conversation
pic help                         # the manual, compiled in
```

[Getting started](docs/manual/start.md) has the rest.

## Coming from Claude Code

pic runs your Claude Code hooks as they are, `pic import --claude` brings a Claude Code transcript in, and where Pi's keys are awkward on a Mac, pic uses Claude Code's.
See [coming from Claude Code](docs/manual/from-claude-code.md).

## Remote control

Watch and steer a running conversation from another terminal or a phone over ssh with `pic attach`
and `pic send`; `/remote-control` (or `pic remote-control`, `pic rc`) shows the command and a QR
code. See [remote control](docs/manual/remote-control.md).

## Documents

- [The manual](docs/manual/start.md): one topic per file
- [The reference](docs/README.md): flags, settings, environment variables, keys, slash and RPC commands, events
- [Architecture](docs/dev/architecture.md) and [durability](docs/dev/durability.md)
- [The implementation plan](docs/design/implementation-plan.md)
- [AGENTS.md](AGENTS.md): how to change pic and where each change is documented

## License

BSD 2-Clause; see [LICENSE](LICENSE). Vendored code and adapted Pi material keep their own licenses; see [NOTICE](NOTICE).
