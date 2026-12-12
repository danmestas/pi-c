# Rosetta precompile workflow

`rosetta precompile` lets local models (such as 9B and 27B parameter models) produce verified C99,
Python, Safe Rust, or Safe Go without fine-tuning. Instead of generating fragile pointer and memory
code directly, the model emits a compact `0xFE:0x06` behavioral S-expression and lets `rosetta`
lower, audit, compile, and verify it deterministically on CPU.

Enable the bundled `rosetta` tool with `--tools +rosetta` or `defaultTools`, and make sure `rosetta`
is on `PATH` (or set `PIC_ROSETTA_BIN`). See [tools](tools.md) for the full tool reference.

## When to use it

Use `0xFE:0x06 -> rosetta precompile` for tasks that fit the six verified Tier-1 families:

- `A1` (`0x01`): sequences and bags (`seq.map`, `seq.filter`, `seq.reduce`, `seq.scan`)
- `A2` (`0x02`): single- and dual-key relations (open-addressed maps, sorted range queries,
  bijective registries, dedup joins, LRU/TTL caches)
- `A3` (`0x03`): sets and membership with automatic Pareto layout selection (`bitword_u64`,
  `flat_bitset`, `chunked_bitset`, `open_addr_hashset`)
- `A5` (`0x05`): growable byte buffers, JSON/CSV transducers, UTF-8 truncation, bounded identifier
  FSMs, span splicing, ANSI wrapping
- `A8` (`0x08`): bump arenas with mark/rewind, transactional key-value parsers with rollback,
  refcounted pool DAGs, scoped resource ledgers
- `A9` (`0x09`): associative parallel map, scan, and reduce kernels

When a task requires bit-exact extern ABI layouts (`B1`), canonical binary wire formats (`B2`),
constant-time cryptography (`B3`), volatile MMIO (`B4`), or escaping interior pointers (`B5`), emit
a `pin.guard` with `repr 0x00` exact. `rosetta precompile` treats `--force-abstract` on any `B1-B5`
spec as a hard soundness refusal (exit code `3`).

## Zero-training Pass@K workflow

1. Fetch the exact `0xFE:0x06` grammar card so the model has every template and required op field:

   ```json
   {"action": "precompile", "prompt": true}
   ```

   From a shell, `rosetta precompile --prompt` prints the same card in plain text.

2. Have the model draft `K` (typically `4`) compact `0xFE:0x06` S-expression specs into a JSONL
   file (`drafts.jsonl`), one `{"dsl": "(rosetta.0xFE06 ...)"}` object per line.

3. Run deterministic verifier-picked Pass@K against the task's test harness:

   ```json
   {
     "action": "precompile",
     "candidates": "drafts.jsonl",
     "pick": true,
     "verify": true,
     "target": "c99",
     "test": "harness.c",
     "out": "out.c"
   }
   ```

   `rosetta` parses each draft (stripping `<think>` blocks and Markdown fences), runs PNVI/UB and
   optional Z3 checks, compiles C99 with `-O2 -std=c99 -Wall -Wextra -Werror
   -fsanitize=address,undefined`, executes the test harness, and writes the first verified passing
   candidate to `out.c`.

4. For a single known-good spec file (`.r06`, `.json`, or `.fhir`), call `precompile` directly:

   ```json
   {
     "action": "precompile",
     "spec": "spec.r06",
     "target": "c99",
     "verify": true,
     "test": "harness.c",
     "out": "out.c"
   }
   ```

## Installing as a skill

To load this workflow with `/skill:rosetta-precompile` in a session (see
[prompts and skills](prompts-and-skills.md)), copy the following into
`~/.pic/skills/rosetta-precompile/SKILL.md` or a trusted workspace's
`.pic/skills/rosetta-precompile/SKILL.md`:

```markdown
---
name: rosetta-precompile
description: >-
  Zero-training 0xFE:0x06 to rosetta precompile workflow for local models. Use when implementing
  A1/A2/A3/A5/A8/A9 data structures, streams, arenas, or kernels in C99/Rust/Go/Python with
  deterministic ASan/UBSan and Z3 verifier-picked Pass@K.
---

# Rosetta 0xFE:0x06 Precompile Workflow

1. Call the `rosetta` tool with `{"action":"precompile","prompt":true}` to load the exact
   `0xFE:0x06` grammar card (or run `rosetta precompile --prompt`).
2. Check whether any `B1-B5` boundary pin applies (extern ABI, wire format, constant-time crypto,
   volatile MMIO, escaping interior pointer). Never force abstract rewrites on pinned specs.
3. Draft 1-4 compact `(rosetta.0xFE06 ...)` S-expressions matching the task's exact struct names,
   function names, types, and return codes into `drafts.jsonl` (`{"dsl": "..."}` per line).
4. Call `rosetta` with `{"action":"precompile","candidates":"drafts.jsonl","pick":true,
   "verify":true,"target":"c99","test":"harness.c","out":"out.c"}`.
5. Inspect the JSON report: if `picked_index` is null, read the per-candidate `stage` and `error`
   fields, fix the `0xFE:0x06` op parameters, and re-run.
```
