# Native durable coding harness

Source mapping for a prospective C coding-agent harness with Pi-like behavior, Pi Durable-like recovery contracts, and context-backed storage and knowledge retrieval. No harness has been implemented.

## Start here

1. [Implementation and qualification plan](docs/implementation-plan.md)
2. [Core acceptance catalog](docs/acceptance-catalog.md)
3. [End-to-end and nightly conformance plan](docs/e2e-conformance.md)
4. [Contract map and evidence guide](docs/README.md)
5. [Coding harness feature map](docs/harness-features.md)
6. [Durable execution contracts](docs/durability-contracts.md)
7. [Provider and message contracts](docs/provider-contracts.md)
8. [Context integration boundary and qualification requirements](docs/context-boundary.md)
9. [Context API proposal](docs/context-api-proposal.md)
10. [S1 transaction proof results](docs/s1-results.md)

## Reference checkout

`reference/pi` is a **depth-one, detached checkout** of the Pi monorepo, which contains both the coding harness and `packages/durable`.

- Upstream: <https://github.com/earendil-works/pi>
- Revision: `cead615b48b80d1c61eecab2f0b576d16eeaf4c5`
- Machine-readable provenance: [reference/pi.lock.json](reference/pi.lock.json)
- License: [upstream MIT license](reference/pi/LICENSE)

This is design/test reference material, not a build or runtime dependency. No npm dependencies were installed and no upstream code or tests were executed for this mapping. Instructions within the reference checkout belong to that upstream project, not to this prospective harness.

Verify the pin and shallow state:

```sh
git -C reference/pi rev-parse HEAD
git -C reference/pi rev-parse --is-shallow-repository
git -C reference/pi status --porcelain -uall
```

A reference update is deliberate: fetch the desired revision, keep history shallow, detach at it, update the lock, and revalidate affected source links and behavioral claims. Do not update silently to a moving branch.

If source is copied or adapted rather than independently implemented, preserve applicable copyright and license notices.

## Building

```sh
make            # build/pic/release/pic
make test-pic   # build it and run every suite
make bench-pic  # compare timings with bench/baselines/<OS>-<arch>.tsv
```

The build uses `CC` (default `cc`) and compiles with `-Werror`. It is warning-clean under clang and under gcc; gcc's `-Wformat-truncation` (which clang does not have) is turned off in the Makefile because a clipped error or display string is the intended outcome there.

## Local S0 qualification

The test infrastructure is under development; no production harness is implemented. See [actual results and open gates](docs/s0-results.md).

```sh
make local-evidence # all local gates + retained, hash-checked fixture evidence
make check          # metadata, native fixtures/replay, and MC/DC probe
make sanitize       # ASan + UBSan fixture checks; no leak claim
make fuzz-smoke     # bounded C libFuzzer smoke
make bench          # informational native fixture measurements
make test-remote     # local-only supervisor/collection regressions
make test-context    # real context/Fossil transaction substrate proof
make test-context-sanitize # same proof under ASan/UBSan
make filc-remote REMOTE_RUN=/absolute/completed/filc-run # verify remote receipt
make qualify        # remains GATED; not a production release check yet
```

C owns core tests and measurement, Make/shell owns orchestration, and small Python helpers validate metadata or parse reports. A narrow remote lifecycle and real Fil-C run have now passed with all run-owned units/workspaces removed. The context transaction probe also passes; see [S1 results](docs/s1-results.md) and [the API proposal](docs/context-api-proposal.md). No public context API or production harness has been implemented.

## Boundaries

- Searchable, redacted memory is not a lossless execution journal.
- Native C capability parity does not imply TypeScript extension or SDK compatibility.
- Local SQLite recovery does not imply external exactly-once effects or multi-machine execution failover.
- The development plan includes DST, MC/DC, fuzzing, sanitizers, and Fil-C; production targets an optimized native build with correctness checks and durability intact.
