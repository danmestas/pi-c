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

On macOS, a reply that calls web fetch or web search runs its tools one at a time to avoid a
DNS crash in parallel workers.

## Web fetch

`web_fetch {url, max_chars}` reads a public web page: pic does the request itself (its own HTTP and
TLS, nothing to install), and the model gets text. It is on by default; `--exclude-tools web_fetch`
or `-web_fetch` leaves it out, and the `offline` setting refuses it, saying so.

- HTML becomes markdown: headings, links (made absolute), lists, code blocks, quotes and tables
  stay; scripts, styles and navigation go. Plain text and JSON come back as they are. Images, PDFs
  and other binary types are refused with their type and size.
- It follows up to five redirects, gives up at 5 MB or after 30 seconds, and takes `http://` and
  `https://` only. A page behind a login is not reachable: there are no cookies or credentials.
- It will not fetch from your own machine or network: addresses that are private (10.x, 192.168.x,
  172.16-31.x), loopback, link-local, carrier-grade NAT, multicast or reserved, and cloud metadata
  addresses such as 169.254.169.254, are refused. The check is made on the address pic connects to,
  so a name that resolves to one is refused too, and so is a redirect to one. To read something on
  your network, use `bash` and `curl`.
- The text is cut to `max_chars` (default 20000, at most 50000), and the notice says where the whole
  page is kept: read it with `read` and an offset and limit, as with a long command's output.

The call is a GET, so after a crash a call that had started runs again. PreToolUse hooks and the
secret guard see it like any tool call, so a hook can refuse a URL ([hooks](hooks.md)).

## Web search

`web_search {query, count}` searches the web. The model sees one tool by that name; what answers it
depends on the model.

**Cost, and how to turn it off.** When the model's provider has its own search, that provider runs
it and **charges for each search on your account there**, besides the tokens the results use
(Anthropic's is $10 per 1,000 searches on its API; check each provider's current pricing). It is on
by default. `pic settings webSearch brave` makes every search Brave's, which spends nothing on the
provider's meter; `--exclude-tools web_search` (or `-web_search`, or the same in `defaultTools`)
removes the tool altogether; `offline` refuses it.

- **The provider's own search**, for Anthropic, OpenAI (an API key or a ChatGPT sign-in), xAI,
  OpenRouter and Gemini 3 and later (Google Search grounding; earlier Geminis cannot mix it with
  pic's tools).
  pic declares the provider's search tool in place of its own, the provider runs the searches, and
  its answer carries them with their sources. The search and its citations are kept in the
  conversation as they came, so a resumed conversation sends them back and a crash never searches
  twice for a reply that was recorded. The transcript shows the query and a list of sources, with
  control characters dropped.
- **Brave Search**, otherwise: pic's own function (below), when a Brave key is set.
- **Stack Overflow**, when there is neither: the same function asks Stack Exchange's public search,
  which needs no key ([below](#stack-overflow)). It finds questions and answers, not the web, so it
  suits an error message or a programming question. Because `web_search` is on by default, any
  model without its own search and without a Brave key sends model-written queries to Stack
  Exchange (`api.stackexchange.com`) with no opt-in; `--exclude-tools web_search` or `offline`
  turns it off.
- With a ChatGPT sign-in, OpenAI lets a model or a workspace's policy turn web search off; if
  requests then fail, `pic settings webSearch brave` uses pic's search instead.

The tool is offered to every model, since one of the three can always answer. A conversation fixes
its tools at its first request; after a switch of model `web_search` is whichever of the provider's
search or pic's function the new model can use. Before the first request, `/tools` and the RPC tool
list do not show `web_search` for a provider's search; it appears once the first request has been
made.

The provider's search is used only when pic can decide beforehand: in `ask-all` and `read-only` the
call is pic's own (Brave's, or Stack Overflow's with no key), which [permission
modes](permissions.md) ask about or refuse as they do `web_fetch`, since pic cannot ask before a
call the provider makes itself. If
the mode, the setting or `offline` changes in a conversation that already searched through its
provider, those searches are sent back as plain text (the query and the sources), and a reply
that also called a tool is sent as another model would be sent it, without its reasoning.

**What pic cannot see.** A search the provider runs is part of the model's reply: pic never runs it,
so [PreToolUse hooks](hooks.md) do not see it, the secret guard cannot check its query, and a
permission mode cannot ask about it (hence the rule above). The query is whatever the provider's
model wrote, and it may include text from your conversation. To keep queries under pic's hooks and
guard, set `webSearch` to `brave`: Brave's search is a call pic makes, which they see.

### Brave Search

pic's own `web_search` asks [Brave Search](https://brave.com/search/api/) and returns a numbered
list: a title, the address and a short snippet for each result. The model reads a page it likes with
`web_fetch`.

- It needs a Brave Search API key. Add it once with `pic login brave-search` (or
  `/login brave-search`), which seals it as it does any key ([credentials](credentials.md)), or
  set `BRAVE_API_KEY`. With neither, searches go to [Stack Overflow](#stack-overflow). pic reads
  the key stored under its default name, so a key saved only with `--as NAME` is not used.
  The key is sent to Brave only, as a header, and is never shown to the model or written to the
  journal.
- `count` is how many results, 5 by default and at most 10. The query is at most 400 characters.
  A reply over 2 MB or a search that takes over 20 seconds fails. Snippets are cut to 500 characters.
- Markup and entities in titles and snippets become plain text and control characters are dropped,
  because the words come from the open web.
- A failure says which: a refused key, an exhausted quota (HTTP 429, with the wait Brave names), or
  Brave's status.

The query leaves your machine for Brave, so [permission modes](permissions.md) count the call as a
change: `ask-all` asks, `read-only` refuses. A call that had started runs again after a crash.
PreToolUse hooks and the secret guard see it like any tool call (the hook name is `WebSearch`; the
provider's own searches are not calls pic runs, so hooks do not see them).

### Stack Overflow

With no Brave key (and no provider search), pic's default-on `web_search` sends model-written
queries to [Stack Exchange's search](https://api.stackexchange.com/) of Stack Overflow, with no key
and nothing to set up. Use `--exclude-tools web_search` (or `offline`) to stop it. The answer says
it searched Stack Overflow only, lists each question or answer with its address, whether it was
answered or accepted, its score and a short excerpt, and notes that Stack Overflow content is
user-contributed under CC BY-SA (follow each link for its author and license); the model reads one
with `web_fetch`.

- Stack Exchange allows 300 searches a day from one internet address without a key, shared by
  everything on that address. When few are left the result says how many; when none are, it says
  so and how to add a Brave key.
- When Stack Exchange asks for a pause, pic keeps that time and answers searches before it without
  asking, saying how long to wait.
- `count`, the query limit, the 2 MB and 20 second caps, the cleaning of titles and excerpts,
  `offline`, permission modes and hooks are as for Brave.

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

## Images

When `read`, `@file`, `--image`, Ctrl+V paste, MCP resources or codemode read an image, pic
converts BMP to PNG (`[Image converted from image/bmp to image/png.]`) and, with `images.autoResize`
on (the default), scales images past 2000x2000 pixels or 4.5 MB of base64 (and normalizes JPEG/WebP
EXIF orientation) to fit inline provider limits. A resized image carries a coordinate mapping note
(`[Image: original WxH, displayed at NWxNH. Multiply coordinates by S to map to original image.]`).
Turn auto-resizing off with `pic settings images.autoResize false`; oversized images past 8000 px
a side or 4.5 MB are then refused or omitted instead of scaled.

Setting `images.blockImages` to `true` (`pic settings images.blockImages true`) prevents images
from being attached by tools or user inputs and strips any images already stored in the
conversation before sending requests to the model, replacing them with `Image reading is disabled.`.

## Alpha

`alpha {action, target, path, hash, symbol, line, include_headers, rev_a, rev_b, version, branch,
under, repo, lang, clones, no_noise, brief, limit}` runs `zit alpha --json`, `zit diff --semantic`,
and `zit blame --semantic` for structural clone lookup, sparse declaration slicing, noise-free
semantic diffs, per-line blame, and history over a zit repository (standard source trees and
Layout A MAST repositories alike). It is off by default; enable it with `--tools +alpha` or
`defaultTools`. Set `PIC_ZIT_BIN` to point at a specific `zit` binary instead of `zit` on `PATH`.

- `index` builds `.zit-cache/alpha`; `locate` finds clones by `alpha_hash` prefix, file or leaf
  path, or `clones: true`; `log` walks `path`'s history newest-first (`no_noise: true` omits pure
  format, comment, and rename commits).
- `slice` calls `zit alpha locate --json` for `target` (or `path` with optional `line`, `hash`, or
  `symbol`), reads only the matched declaration line ranges from disk inside the repository root,
  and when `include_headers` is `true` (the default) prefixes each touched file once with a
  compact read-only file-header closure (up to 4 KB per file: top-level `#include`, `#define`,
  `typedef`, `struct`/`enum`/`union`, and `static const`/`extern` globals in C/H; top-level
  `@import`, `const`/`var`, `pub const`/`pub var`, and `struct`/`enum`/`union` declarations in
  Zig, skipping function bodies). Set `include_headers: false` to return only the matched slices.
- `diff` runs `zit diff --semantic`, suppressing pure formatting, comment, and local-variable
  rename noise (working tree by default, or `rev_a`/`rev_b`, `version`, or `branch`; optional
  `path` filter and `brief: true`).
- `blame` runs `zit blame --semantic` for noise-free per-line provenance of `path` (optional
  `version` and `limit`), or with both `rev_a` and `rev_b` runs `zit alpha blame --json` to
  classify changes to `path` as `UNTOUCHED`, `NOISE`, `LITERAL/CALLEE`, or `STRUCTURAL_LOGIC`.
- If the configured `zit` binary does not support `--semantic`, `diff` and per-line `blame` return
  an error pointing to upgrading `zit` or setting `PIC_ZIT_BIN`.
- The tool runs `zit` directly with no shell, times out after 30 seconds, caps returned text at
  50 KB (keeping full output for `read`), is read-only under [permission modes](permissions.md),
  and is replay-safe after a crash.

## Rosetta

`rosetta {action, subaction, ...}` invokes the unified pure-CPU `rosetta` CLI with `--json` output
directly through the external-program seam (no shell interpolation). It is off by default; enable
it with `--tools +rosetta` or `defaultTools`. Set `PIC_ROSETTA_BIN` to point at a specific
`rosetta` binary instead of looking up `rosetta` on `PATH`.

- `query`: sub-2ms deterministic CPU StructuralIndex and Infini-gram FHIR motif queries (`repo`,
  `fn`, `callers`, `callees`, `clones`, `motif`, `caps`, `stats`, `limit`, `cache`,
  `rebuild_cache`).
- `drift-spec`: pure-CPU spec-to-`FHIR0001` semantic drift checks across a repository or a single
  source/FHIR leaf (`repo`, `src`, `fhir`, `spec`, `top`, `threshold`, `fail_on_alarm`).
- `intent`: Pareto representation layout advisor and `0x09 OVERLAY_REPR` emitter (`subaction`:
  `list`, `inspect` with `kernel`/`select`/`emit_overlay`, `infer` with `path`, `explain` with
  `before`/`after`/`fail_on_cliff`, or `calibrate` with optional `out`). Exit code `3`
  (`ESCAPE_UNSOUND`) is surfaced as a hard error.
- `edit`: comment-safe Matching-Lens structural edits over `.fhir` and `.fskn` leaves (`subaction`:
  `verify-getput`, `apply-insert`, or `apply-wrap`, with `fhir`, `fskn`, and operation options).
- `pnvi-check`: zero-malloc C99 ISO/IEC TS 6010:2025 PNVI-ae-udi UB `self-test` or dynamic
  `escape-audit` (`escape_audit`, optional `kernel`; exit code `3` on `ESCAPE_DETECTED`).
- `ci-gate`: unified pure-CPU verification gate (`checks`, `repo`, `before`, `after`, `strict`).
- `precompile`: zero-training `0xFE:0x06` Tier-1 materializer across `A1`, `A2`, `A3`, `A5`, `A8`,
  and `A9` (`spec`, `target`/`lang`, `prompt`, `candidates`, `pick`, `test`, `lockfile`, `out`,
  `emit_fhir`, `verify`, `force_abstract`; exit code `3` on B1-B5 boundary pin refusal). See
  [Rosetta precompile](rosetta-precompile.md) for the Pass@K workflow and skill template.
- `migrate`: standalone C-to-Safe-Go (`CGO_ENABLED=0`, zero `unsafe`) or Safe-Rust library migration
  (`path`/`src`/`repo`, `target` `go` or `rust`, `out`, `pkg`, `c_file`, `include`, `test_c`,
  `intent_opt`, `verify_fhir`, `run_tests`).
- `cfg`: `0x0A OVERLAY_CFG` `#ifdef`/portability and Z3 dead-branch analysis (optional `subaction`
  `audit`, `emit`, `verify`, or `v2-proofs`; `path`/`src`/`repo`/`fhir`, `target`, `out`,
  `emit_overlay`, `verify`, `strict`).
- `compat`: deterministic 25-language target compilability oracle (`path`/`src`/`fhir`/`repo`,
  optional `fn`, `target`, `strict`).
- When `rosetta` is absent from `PATH` or exits non-zero without JSON output, the tool returns a
  structured JSON error object naming the failure without crashing. Output is capped at 50 KB
  (keeping full output for `read`) and commands time out after 60 seconds.
