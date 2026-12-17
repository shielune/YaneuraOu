# yaneuraou-wasm-mate-cfworkers — internal spec for LLM consumers

This document describes the internal contract between the Wasm binary, the
TypeScript loader, and the consumer code. It is intended for code-generating
LLMs and humans extending this package.

## Wasm binary

- Source: `source/engine/yaneuraou-mate-engine/yaneuraou-mate-search.cpp`
- Build edition: `YANEURAOU_EDITION=YANEURAOU_MATE_ENGINE`
- Linker flags (em++):
  - `EM_EXPORT_NAME=YaneuraOu_MATE`
  - `EM_ENVIRONMENT=web`
  - `EM_EXPORTED_RUNTIME_METHODS=['FS','ccall','HEAPU8']`
  - `EM_PTHREAD=0`
  - `EM_INITIAL_MEMORY_SIZE=67108864` (64 MB)
  - `EM_MAXIMUM_MEMORY_SIZE=134217728` (128 MB)
  - `EM_STACK_SIZE=2097152` (2 MB)
  - `EM_CLOSURE=0`
- Emscripten: 5.0.5 (docker image `emscripten/emsdk:5.0.5`)

## Single-thread variant

`source/engine/yaneuraou-mate-engine/yaneuraou-mate-search.cpp` guards
`YaneuraOuMateWorker::start_searching()` with `#if defined(WASM_NO_PTHREAD)`
(defined when `__EMSCRIPTEN__ && !__EMSCRIPTEN_PTHREADS__`).

The single-thread variant runs `solver.mate_dfpn(rootPos, nodes_limit)`
synchronously in the engine's main thread without spawning `std::thread` or
calling `Tools::sleep(100)`. Because the host JS event loop is blocked while
DfPn runs, **`go mate <ms>` time limits are not enforced** — termination is by
`NodesLimit`, `DepthLimit`, or proof completion.

## USI surface

The engine accepts a subset of standard USI:

- `usi` → emits `id name … / id author … / option … / usiok`
- `setoption name <X> value <Y>` (no response)
  - Recognised names: `Threads`, `USI_Hash`, `WriteDebugLog`,
    `GenerateAllLegalMoves`, `PvInterval`, `SolverType`, `NodesLimit`,
    `DepthLimit`, `StrictShortest`, `ExcludeFutileInterposition`
- `isready` → emits `info string DfPn memory allocation , USI_Hash = … [MB]`
  followed by `readyok`
- `position sfen <SFEN>` (no response)
- `go mate <ms>` / `go mate 0` / `go mate infinite` — runs DfPn
  - emits `info time <ms> nodes <N> nps <X> hashfull <H> pv <PV>`
  - emits one of:
    - `checkmate <move> <move> …` — proven mate, USI moves
    - `checkmate nomate` — proven no mate
    - `checkmate timeout` — only in pthread builds
    - `checkmate none` — search aborted by NodesLimit / OOM
- `user game <mate_nodes> <threat_mate_nodes> [moves…]` — O(N) synchronous batch
  - evaluates immediate mate and threat-mate (null-move tsumero) for every ply `0..N` from `startpos` (short-circuits to `nomate` when `MoveList<CHECKS_ALL>` has no legal checks; emits `tsumero_status=in_check` when already in check; respects `StrictShortest` and `ExcludeFutileInterposition`)
  - emits `R\t<ply>\t<mate_status>\t<mate_plies>\t<mate_pv>\t<tsumero_status>\t<tsumero_plies>\t<tsumero_pv>` per ply, terminated by `END`
- `user solve <nodes> <strict:0|1> <exclude_mudaai:0|1> <sfen…>` — synchronous single-position solve
  - emits `SOLVE\t<mate|nomate|unknown>\t<plies>\t<exact_shortest:0|1>\t<mudaai_removed:0|1>\t<nodes>\t<pv>`
- `user eval_attempt <nodes> <strict:0|1> <exclude_mudaai:0|1> <attempt_usi> <sfen…>` — synchronous single-call tsume attempt verifier
  - emits `ATTEMPT\t<verdict>\t<best_plies>\t<attempt_plies>\t<exact_shortest:0|1>\t<reply_usi>\t<best_pv>\t<root_legal_checks>\t<after_reply_checks>`
  - verdicts: `correct`, `also_mates`, `slower_mate`, `proven_nomate`, `not_check`, `uchifuzume`, `illegal`, `unknown`, `invalid_sfen`
  - With `strict=1` (the `evalAttempt` default), `correct` means the representative first move is proven shortest; `also_mates` means an alternative is proven to achieve the same minimum; `slower_mate` requires proof that the candidate mates but cannot achieve the root minimum. A proven refutation remains `proven_nomate` regardless of shortest-proof status.
  - `best_plies` and `attempt_plies` are proven mating upper bounds (zero when unavailable; `null` in TypeScript). `exact_shortest` refers only to the root minimum in the requested rule set. If the proof or comparison is incomplete, return `unknown` even if one or both bounds are known. `strict=0` keeps the legacy, non-proof-based length comparison.
  - When `exclude_mudaai=1`, the raw shortest proof cannot certify the normalized length. The current Post-Search can prove a normalized one-ply mate; for longer results it reports `exact_shortest=0` conservatively. This means strict grading with exclusion enabled may return `unknown` for a multi-ply mate. Set `excludeFutileInterposition: false` to request a strict raw-length proof.
  - `nodes` is a per-search DfPn limit, not a total operation limit. Futility sub-searches use `min(40000, max(10000, nodes / 4))`.
  - `root_legal_checks` and `after_reply_checks` (`-1` when not applicable) are computed directly via YaneuraOu's 128-bit bitboard move generator
- `user legal_moves <sfen…>` → emits `LEGAL\t<count>\t<usi_moves…>` (bitboard `MoveList<LEGAL_ALL>`)
- `user legal_checks <sfen…>` → emits `CHECKS\t<count>\t<usi_moves…>` (bitboard `MoveList<CHECKS_ALL>` / `MoveList<EVASIONS_ALL>`)
- `quit` → terminates

## JS bridge (`wasm_pre.js`)

The Wasm module is wrapped by `source/wasm_pre.js` (linked via `--pre-js`).
It overrides `Module["print"]` so output is delivered to listeners instead
of `console.log`, and exposes:

```ts
instance.postMessage(command: string): void;        // queue USI command
instance.addMessageListener(fn: (line) => void);    // subscribe
instance.removeMessageListener(fn);
instance.terminate();                               // stop processing queue
```

`postMessage` enqueues the command; an internal poll loop drains it via
`Module["ccall"]("usi_command", "number", ["string"], [cmd])`. If `ccall`
returns a non-zero "tryLater", the command is requeued and the poll
back-off doubles.

Output lines are dispatched to listeners on a `setTimeout(0)` to break
the engine's call stack. Listeners receive raw USI lines.

## TypeScript loader (`src/index.ts`)

`createMateEngine(opts)` accepts `wasmBinary` as `ArrayBuffer | Uint8Array` or a
precompiled `WebAssembly.Module` (using `instantiateWasm` for Cloudflare Workers
static `.wasm` imports) and returns an object with:

```ts
send(command: string): void;
solve(req: SolveRequest): Promise<SolveResult>;
solveGame(req: SolveGameRequest): Promise<GameMateRow[]>;
evalAttempt(req: EvalAttemptRequest): Promise<EvalAttemptResult>;
legalMoves(sfen: string, timeoutMs?: number): Promise<string[]>;
legalChecks(sfen: string, timeoutMs?: number): Promise<string[]>;
dispose(): void;
```

`solve()` is serialised through an internal `chain` promise so concurrent
calls cannot interleave. Each `solve()`:

1. Issues `setoption name NodesLimit value <N>`.
2. Issues `position sfen <SFEN>`.
3. Records `lines.length` as `goMark`.
4. Issues `go mate <ms>` (or `go mate 0`).
5. Polls until a `checkmate` line appears in `lines.slice(goMark)`.
6. Parses the slice into a `SolveResult` and clears `lines`.

There is no `usinewgame` between solves — the DfPn hash table is reused.

## Attempt-verdict regression checks

From the repository root, run the native regression against a built
`YANEURAOU_MATE_ENGINE` binary, and the loader regression against a
single-thread WASM build with `EM_ENVIRONMENT=node`:

```sh
python3 script/test_mate_attempt.py source/YaneuraOu-by-gcc
bun script/test_mate_attempt_wasm.ts path/to/yaneuraou.js path/to/yaneuraou.wasm
```

## Memory expectations

- Engine boot: 64 MB heap (the WASM `INITIAL_MEMORY`).
- After `isready` with `USI_Hash=1MB`: heap stays at 64 MB (the 1 MB hash
  fits in unused initial memory).
- After `isready` with `USI_Hash=64MB`: heap grows to ~77 MB (12.8 MB
  engine static + 64 MB hash). `EM_MAXIMUM_MEMORY_SIZE` caps growth at
  128 MB.
- DfPn typically uses < 6 KB per node, so 1 MB hash supports thousands of
  proof-tree entries — enough for practical tsume (3 / 5 / 7 / 9 / 11 ply).

## Performance expectations (ARM64 devcontainer, single thread)

| Problem | DfPn nodes | Engine CPU | Wall (postMessage RTT included) |
|---|---|---|---|
| 3-ply mate | 4-21 | 0-2 ms | 1.7-4.6 ms |
| 7-ply mate | 46-360 | 0-1 ms | 1.7-2.8 ms |
| 11-ply mate | 113-5525 | 0-5 ms | 1.9-6.9 ms |

Wall time on production Workers / browsers is typically dominated by
network and JS event-loop overhead, not the WASM search itself.
