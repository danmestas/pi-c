# pic implementation plan

Replaces the earlier 11-stage plan (preserved in history at check-in `11f47eadde20`), which assumed an embedded context core and front-loaded qualification work. Decisions in force:

- The harness owns its own libfossil-hosted SQLite database (`pic_*` tables). ctx is optional and later receives finished turns through an outbox and a `ctx ingest` command added upstream in ctx. Nothing in the harness waits on ctx.
- C core and tests; Make/POSIX shell orchestration; Python frozen at its current helpers.
- Every stage ends in a command you can run and a test that crashes it. Qualification extras (MC/DC, Fil-C, PGO, contract registry, remote lifecycle) come back only when a stage needs them.

## Stages

1. **Durable loop: done.** Merged at `f4faaeff6422`. Journal, idempotent admission, replay-safe vs replay-unsafe effects, supervised exec, single-writer fencing, 26-case crash suite (`make test-pic`).
2. **Real provider: next, detailed below.**
3. **Usable tool set and context assembly.** read/edit/grep/ls, output limits, cancellation, system prompt and project instructions. Exit: you complete a real task in it.
4. **Sessions.** Resume, fork, compaction; the ctx outbox plus `ctx ingest` upstream (file the ctx issue with real sample records from stage 3 sessions).
5. **Clients and release.** print/JSON mode, then TUI; release qualification with PGO, Fil-C, and MC/DC on the journal and parsers only.

## Stage 2: real provider

**Goal:** `pic run --provider anthropic` completes a small task against the live API with the existing write/exec tools, and survives a crash at any point, including mid-stream.

**Protocol:** Anthropic Messages, streaming SSE, `anthropic-version: 2026-10-21`. Default model `claude-opus-5-5`, overridable with `--model`. That model always thinks: omit `thinking`; set `output_config.effort`. `max_tokens` 64000. Tools are sent with `eager_input_streaming: true`, so pic validates every tool input itself before running it. Server-side fallbacks are on by default (`anthropic-beta: server-side-fallback-2026-07-01`, `"fallbacks": "default"`). `stop_reason` `refusal` ends the turn with an error answer, never a tool run. `max_tokens` ends it as an incomplete answer.

**Modules:**
- `transport_curl.c`: libcurl behind a three-function interface (start request, feed bytes to a callback, finish with status and headers). The only file that includes curl. Timeouts; retry 429/5xx/connection errors with `retry-after` and capped backoff. No retries after any byte of a successful stream.
- `sse.c`: provider-neutral SSE framer (event/data lines, multi-line data, comments, CR/LF variants, size caps). Pure function over bytes; no I/O.
- `anthropic.c`: event decoder (message_start, content_block_start/delta/stop, message_delta, message_stop, ping, error) into an assistant message; request builder.
- JSON uses the vendored SQLite JSON functions (`json_extract`, `json_object`, `json_valid`) on an in-memory connection, not a hand-written parser. SQLite's JSON is already in the binary and fuzzed upstream, and ctx uses the same approach. The hand-written trust boundary is the SSE framer and the event state machine.

**Journal changes:**
- Assistant entries store the provider's raw `content` array verbatim. Requests replay it byte for byte, which keeps thinking signatures valid and the history append-only.
- One assistant message may carry several tool calls: effects gain an ordinal per assistant entry, and the next request sends every tool_result for that turn in one user message.
- New `pic_generation` row per provider request: `intent → started → done | failed`, attempt count, usage, stop reason, provider request id.

**Mid-stream crash semantics:** a provider request is a billed, replay-unsafe effect, but it has no outside-world side effect, so re-requesting is safe; it only costs money. Decision: the partial stream is never journaled. On recovery, a `started` generation is marked `failed (interrupted)` and the turn is re-requested, up to 3 attempts per turn, after which the submission stops with an error. Attempts and any usage seen are recorded, so the cost of a crash is visible. Incremental persistence of partial output is deferred to stage 5, where clients need it.

**Credentials:** the API key comes from `ANTHROPIC_API_KEY` only (`ant` profiles later). It lives in memory for one request, is never journaled, logged, or put in error text, and request headers are never stored. A test runs with a sentinel key and fails if the bytes appear anywhere in the database, WAL, or output.

**Tests (exit criteria):**
- A local fake server (C, test-only, plain HTTP on 127.0.0.1) replays recorded SSE fixtures: text answer; single and parallel tool calls; thinking blocks with signatures; `refusal`; `max_tokens`; error event; 429 then success; 5xx exhaustion; connection cut mid-stream; malformed frames.
- Crash points: after generation started; mid-stream (pic killed while the server is streaming); after generation committed. Recovery re-requests; the crash suite verifies attempts, final state, and no duplicate tool runs.
- Fuzz targets for the SSE framer and the event decoder, seeded from the fixtures; saved crashes become regressions.
- Sentinel-key leak test as above.
- `make test-pic` stays green; sanitizer build for all of the above.
- One live smoke run against the real API once the fake-server suite passes: a small task, expected cost cents, run with your approval of the key source.

**Out of scope:** OpenAI-family decoders (a second decoder later on the same framer), prompt caching tuning, message threads, compaction, token counting.
