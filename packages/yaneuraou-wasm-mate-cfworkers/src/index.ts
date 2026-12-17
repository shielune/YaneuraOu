/**
 * @ultemica/yaneuraou-wasm-mate-cfworkers
 *
 * YaneuraOu mate (tsume) solver for Cloudflare Workers / browser.
 *
 * Single-threaded WASM build (`EM_PTHREAD=0`). Runs anywhere a normal
 * fetch handler runs — no SharedArrayBuffer, no COOP/COEP headers.
 *
 * No eval / book files. The mate engine searches by DfPn and only needs a
 * small hash table (`USI_Hash`, 1MB is plenty for problems up to ~15 ply).
 *
 * The Wasm binary is built with `--pre-js wasm_pre.js`, which exposes:
 *   - `instance.postMessage(cmd)` — queue a USI command
 *   - `instance.addMessageListener(fn)` — subscribe to engine stdout
 *   - `instance.removeMessageListener(fn)`
 *   - `instance.terminate()`
 *
 * ## Usage (browser)
 *
 * ```ts
 * import { createMateEngine } from "@ultemica/yaneuraou-wasm-mate-cfworkers";
 * import YaneuraOuFactory from "@ultemica/yaneuraou-wasm-mate-cfworkers/engine";
 * import wasmUrl from "@ultemica/yaneuraou-wasm-mate-cfworkers/wasm?url";
 *
 * const wasmBinary = await fetch(wasmUrl).then((r) => r.arrayBuffer());
 * const engine = await createMateEngine({ factory: YaneuraOuFactory, wasmBinary });
 *
 * const result = await engine.solve({ sfen: "...", nodesLimit: 100_000, strict: true, excludeFutileInterposition: true });
 * // result.status === "mate"
 * // result.moves === ["B*5g", "4h5h", "7i6i"]
 * // result.exactShortest reports whether the returned length is proven minimal
 * ```
 */

// -------------------------------------------------------------------
// Types
// -------------------------------------------------------------------

/** Emscripten module factory returned by `import YaneuraOu from "…/yaneuraou.js"`. */
export type YaneuraOuFactory = (opts?: {
  wasmBinary?: ArrayBuffer | Uint8Array;
  locateFile?: (path: string) => string;
  print?: (line: string) => void;
  printErr?: (line: string) => void;
  [key: string]: unknown;
}) => Promise<YaneuraOuInstance>;

/** Runtime instance produced by the factory. `wasm_pre.js` injects the USI bridge. */
export interface YaneuraOuInstance {
  postMessage(command: string): void;
  addMessageListener(listener: (line: string) => void): void;
  removeMessageListener(listener: (line: string) => void): void;
  terminate(): void;
  HEAPU8: Uint8Array;
}

export interface CreateMateEngineOptions {
  /** `yaneuraou.js` from `import` or `require`. */
  factory: YaneuraOuFactory;
  /**
   * `.wasm` binary or precompiled `WebAssembly.Module`
   * (e.g. `import wasm from "@ultemica/yaneuraou-wasm-mate-cfworkers/wasm"` on Cloudflare Workers).
   */
  wasmBinary: ArrayBuffer | Uint8Array | WebAssembly.Module;
  /** DfPn hash size in MB. Default `1`. 1MB is enough for typical practical-game tsume. */
  usiHash?: number;
  /** `usi` handshake timeout in ms. Default `5_000`. */
  handshakeTimeoutMs?: number;
  /** `isready` timeout in ms. Default `10_000`. */
  readyTimeoutMs?: number;
}

export interface SolveRequest {
  /** SFEN string (the part after `position sfen`). */
  sfen: string;
  /**
   * Time limit in ms passed as `go mate <ms>`.
   * `0` (default) is treated as no time limit — search runs until either
   * mate is found or `nodesLimit` is hit. Note: in single-threaded WASM the
   * time limit is ignored by the engine; use `nodesLimit` instead.
   */
  byoyomi?: number;
  /** Node limit (0 = unlimited). Default `0`. */
  nodesLimit?: number;
  /** Ply upper bound (0 = unlimited). Default `0`. */
  depthLimit?: number;
  /**
   * Attempt to prove shortest mate length via `DepthLimit` step-down + odd-ply binary search.
   * Default `false`.
   */
  strict?: boolean;
  /**
   * Exclude strictly proven futile drop interpositions (無駄合い) via KomoringHeights-inspired Post-Search.
   * Default `false`.
   */
  excludeFutileInterposition?: boolean;
}

export type SolveStatus =
  | "mate" // mating sequence found
  | "nomate" // proven no mate
  | "timeout" // search aborted by time (multi-thread builds only)
  | "none"; // search aborted by NodesLimit / out of memory

export interface SolveResult {
  status: SolveStatus;
  /** Mating sequence (USI moves). Empty unless `status === "mate"`. */
  moves: string[];
  /** True only when the returned length is proven shortest under the requested rules. */
  exactShortest: boolean;
  /** True when one or more futile drop interpositions (無駄合い) were pruned from the line. */
  futileInterpositionExcluded: boolean;
  /** Search node count (from the engine's last `info` line). */
  nodes: number | null;
  /** Engine-reported elapsed time in ms (from the engine's last `info time`). */
  timeMs: number | null;
  /** Wall-clock elapsed since the `go mate` command was sent. */
  wallMs: number;
  /** Last `info` line, for debugging. */
  lastInfo: string | null;
}

export type BatchMateStatus = "mate" | "nomate" | "unknown" | "foul";
export type BatchTsumeroStatus = BatchMateStatus | "in_check";

export interface SolveGameRequest {
  /** USI moves from startpos. */
  moves: string[];
  /** Immediate-mate DfPn node limit per ply. Default `10_000`. */
  mateNodes?: number;
  /** Threat-mate (null-move tsumero) DfPn node limit per ply (`0` skips threat-mate). Default `10_000`. */
  threatMateNodes?: number;
  /** Wall timeout in ms. Default `60_000`. */
  timeoutMs?: number;
  /** Attempt to prove shortest mate length for every mating ply. Default `false`. */
  strict?: boolean;
  /** Exclude strictly proven futile drop interpositions (無駄合い). Default `false`. */
  excludeFutileInterposition?: boolean;
}

export interface GameMateRow {
  ply: number;
  mateStatus: BatchMateStatus;
  matePlies: number | null;
  mateMoves: string[];
  tsumeroStatus: BatchTsumeroStatus;
  tsumeroPlies: number | null;
  tsumeroMoves: string[];
}

export type AttemptVerdict =
  | "correct"
  | "also_mates"
  | "slower_mate"
  | "proven_nomate"
  | "not_check"
  | "uchifuzume"
  | "illegal"
  | "unknown"
  | "invalid_sfen";

export interface EvalAttemptRequest {
  /** SFEN string of the tsume position. */
  sfen: string;
  /** Candidate USI move played by the user (e.g. `G*1c` or `2e2d`). */
  attemptMove: string;
  /** DfPn node budget per sub-search (not an aggregate limit). Default `100_000`. */
  nodesLimit?: number;
  /** Require a shortest-mate proof for definitive length verdicts. Default `true`. */
  strict?: boolean;
  /** Exclude futile drop interpositions (無駄合い). Default `true`. */
  excludeFutileInterposition?: boolean;
  /** Wall timeout in ms. Default `30_000`. */
  timeoutMs?: number;
}

export interface EvalAttemptResult {
  /** With strict mode, an unresolved length comparison is "unknown", even for a proven mate. */
  verdict: AttemptVerdict;
  /** Upper bound from the representative root solution, null if none was found. */
  bestPlies: number | null;
  /** Proven upper bound for the candidate, possibly present with verdict "unknown". */
  attemptPlies: number | null;
  /** Whether bestPlies is proven shortest under the requested rules (not a candidate proof flag). */
  exactShortest: boolean;
  /** Defender's refuting USI reply when `verdict === "proven_nomate"`. */
  refutationReply: string | null;
  bestMoves: string[];
  /** Exact 128-bit bitboard count of legal checks in the root position. */
  rootLegalChecks: number | null;
  /** Exact 128-bit bitboard count of attacker's remaining legal checks after `refutationReply` (`0` = 王手切れ). */
  afterReplyChecks: number | null;
  wallMs: number;
}

export interface MateEngine {
  /** Send a raw USI command. */
  send(command: string): void;
  /** Solve a single position. Calls are serialized. */
  solve(req: SolveRequest): Promise<SolveResult>;
  /** Solve immediate mate and null-move tsumero for every ply of a game in one O(N) batch. */
  solveGame(req: SolveGameRequest): Promise<GameMateRow[]>;
  /** Evaluate a user's candidate move in a tsume position (verdict, refutation, representative mating line). */
  evalAttempt(req: EvalAttemptRequest): Promise<EvalAttemptResult>;
  /** Fast 128-bit bitboard enumeration of all legal USI moves for `sfen`. */
  legalMoves(sfen: string, timeoutMs?: number): Promise<string[]>;
  /** Fast 128-bit bitboard enumeration of all legal checking USI moves for `sfen`. */
  legalChecks(sfen: string, timeoutMs?: number): Promise<string[]>;
  /** Release the engine. Safe to call multiple times. */
  dispose(): void;
}

// -------------------------------------------------------------------
// Implementation
// -------------------------------------------------------------------

export async function createMateEngine(
  opts: CreateMateEngineOptions,
): Promise<MateEngine> {
  const usiHash = opts.usiHash ?? 1;
  const handshakeTimeout = opts.handshakeTimeoutMs ?? 5_000;
  const readyTimeout = opts.readyTimeoutMs ?? 10_000;

  const lines: string[] = [];
  const isCompiledModule =
    typeof WebAssembly !== "undefined" &&
    opts.wasmBinary instanceof WebAssembly.Module;
  const factoryOpts: Parameters<YaneuraOuFactory>[0] = isCompiledModule
    ? {
        instantiateWasm(
          imports: WebAssembly.Imports,
          receiveInstance: (
            instance: WebAssembly.Instance,
            module?: WebAssembly.Module,
          ) => void,
        ) {
          const mod = opts.wasmBinary as WebAssembly.Module;
          WebAssembly.instantiate(mod, imports).then((inst) => {
            receiveInstance(inst, mod);
          });
          return {};
        },
      }
    : { wasmBinary: opts.wasmBinary as ArrayBuffer | Uint8Array };
  const instance = await opts.factory(factoryOpts);
  instance.addMessageListener((line) => {
    lines.push(line);
  });

  await sendAndWait(
    instance,
    "usi",
    () => lines.includes("usiok"),
    handshakeTimeout,
    "usi -> usiok timeout",
  );

  instance.postMessage(`setoption name USI_Hash value ${usiHash}`);

  const initMark = lines.length;
  await sendAndWait(
    instance,
    "isready",
    () => lines.slice(initMark).includes("readyok"),
    readyTimeout,
    "initial isready -> readyok timeout",
  );

  let chain: Promise<unknown> = Promise.resolve();
  const serial = <T>(fn: () => Promise<T>): Promise<T> => {
    const next = chain.then(fn, fn);
    chain = next.catch(() => undefined);
    return next;
  };

  async function solveOne(req: SolveRequest): Promise<SolveResult> {
    instance.postMessage(
      `setoption name NodesLimit value ${req.nodesLimit ?? 0}`,
    );
    instance.postMessage(
      `setoption name DepthLimit value ${req.depthLimit ?? 0}`,
    );
    instance.postMessage(
      `setoption name StrictShortest value ${req.strict ? "true" : "false"}`,
    );
    instance.postMessage(
      `setoption name ExcludeFutileInterposition value ${req.excludeFutileInterposition ? "true" : "false"}`,
    );
    instance.postMessage(`position sfen ${req.sfen}`);
    const goMark = lines.length;
    const t0 = nowMs();
    const cmd = req.byoyomi && req.byoyomi > 0
      ? `go mate ${req.byoyomi}`
      : "go mate 0";
    instance.postMessage(cmd);
    const ok = await waitFor(
      () => lines.slice(goMark).some((l) => l.startsWith("checkmate")),
      (req.byoyomi ?? 0) + 60_000,
    );
    const wallMs = nowMs() - t0;
    if (!ok) {
      throw new Error(`go mate -> checkmate timeout (wall ${wallMs}ms)`);
    }
    return parseSolveResult(lines.slice(goMark), wallMs);
  }

  function solve(req: SolveRequest): Promise<SolveResult> {
    return serial(async () => {
      const result = await solveOne(req);
      lines.length = 0;
      return result;
    });
  }

  function solveGame(req: SolveGameRequest): Promise<GameMateRow[]> {
    return serial(async () => {
      const mateNodes = req.mateNodes ?? 10_000;
      const threatMateNodes = req.threatMateNodes ?? 10_000;
      const timeoutMs = req.timeoutMs ?? 60_000;
      instance.postMessage(
        `setoption name StrictShortest value ${req.strict ? "true" : "false"}`,
      );
      instance.postMessage(
        `setoption name ExcludeFutileInterposition value ${req.excludeFutileInterposition ? "true" : "false"}`,
      );
      const startMark = lines.length;
      const cmd =
        req.moves.length > 0
          ? `user game ${mateNodes} ${threatMateNodes} ${req.moves.join(" ")}`
          : `user game ${mateNodes} ${threatMateNodes}`;
      const t0 = nowMs();
      instance.postMessage(cmd);
      const ok = await waitFor(
        () => lines.slice(startMark).includes("END"),
        timeoutMs,
      );
      const wallMs = nowMs() - t0;
      if (!ok) {
        throw new Error(`user game -> END timeout (wall ${wallMs}ms)`);
      }
      const rows = parseGameRows(lines.slice(startMark));
      lines.length = 0;
      return rows;
    });
  }

  function evalAttempt(req: EvalAttemptRequest): Promise<EvalAttemptResult> {
    return serial(async () => {
      const nodes = req.nodesLimit ?? 100_000;
      const strict = req.strict ?? true;
      const mudaai = req.excludeFutileInterposition ?? true;
      const timeoutMs = req.timeoutMs ?? 30_000;
      const startMark = lines.length;
      const cmd = `user eval_attempt ${nodes} ${strict ? 1 : 0} ${mudaai ? 1 : 0} ${req.attemptMove} ${req.sfen}`;
      const t0 = nowMs();
      instance.postMessage(cmd);
      const ok = await waitFor(
        () => lines.slice(startMark).some((l) => l.startsWith("ATTEMPT\t")),
        timeoutMs,
      );
      const wallMs = nowMs() - t0;
      if (!ok) {
        throw new Error(`user eval_attempt -> ATTEMPT timeout (wall ${wallMs}ms)`);
      }
      const res = parseAttemptResult(lines.slice(startMark), wallMs);
      lines.length = 0;
      return res;
    });
  }

  function queryMoveList(
    subcmd: "legal_moves" | "legal_checks",
    prefix: "LEGAL\t" | "CHECKS\t",
    sfen: string,
    timeoutMs = 5_000,
  ): Promise<string[]> {
    return serial(async () => {
      const startMark = lines.length;
      instance.postMessage(`user ${subcmd} ${sfen}`);
      const ok = await waitFor(
        () => lines.slice(startMark).some((l) => l.startsWith(prefix)),
        timeoutMs,
      );
      if (!ok) {
        throw new Error(`user ${subcmd} -> ${prefix.trim()} timeout`);
      }
      const line = lines.slice(startMark).find((l) => l.startsWith(prefix)) ?? "";
      lines.length = 0;
      const parts = line.split("\t");
      const count = Number(parts[1] ?? -1);
      if (count < 0) return [];
      return parts[2]?.trim() ? parts[2].trim().split(/\s+/).filter(Boolean) : [];
    });
  }

  function legalMoves(sfen: string, timeoutMs?: number): Promise<string[]> {
    return queryMoveList("legal_moves", "LEGAL\t", sfen, timeoutMs);
  }

  function legalChecks(sfen: string, timeoutMs?: number): Promise<string[]> {
    return queryMoveList("legal_checks", "CHECKS\t", sfen, timeoutMs);
  }

  function send(command: string): void {
    instance.postMessage(command);
  }

  function dispose(): void {
    try {
      instance.terminate();
    } catch {
      /* ignore */
    }
  }

  return { send, solve, solveGame, evalAttempt, legalMoves, legalChecks, dispose };
}

// -------------------------------------------------------------------
// Helpers
// -------------------------------------------------------------------

const nowMs = (): number =>
  typeof performance !== "undefined" ? performance.now() : Date.now();

const sleep = (ms: number): Promise<void> =>
  new Promise((r) => setTimeout(r, ms));

async function waitFor(
  pred: () => boolean,
  timeoutMs: number,
): Promise<boolean> {
  const start = Date.now();
  while (Date.now() - start < timeoutMs) {
    if (pred()) return true;
    await sleep(1);
  }
  return false;
}

async function sendAndWait(
  instance: YaneuraOuInstance,
  command: string,
  pred: () => boolean,
  timeoutMs: number,
  errorMsg: string,
): Promise<void> {
  instance.postMessage(command);
  const ok = await waitFor(pred, timeoutMs);
  if (!ok) throw new Error(errorMsg);
}

function parseSolveResult(
  goLines: string[],
  wallMs: number,
): SolveResult {
  const checkmateLine = goLines.find((l) => l.startsWith("checkmate")) ?? "";
  const lastInfo = [...goLines]
    .reverse()
    .find((l) => l.startsWith("info ") && !l.startsWith("info string ")) ?? null;

  const tokens = checkmateLine.split(/\s+/).slice(1);
  const status: SolveStatus = (() => {
    if (tokens.length === 0) return "none";
    const head = tokens[0];
    if (head === "nomate") return "nomate";
    if (head === "timeout") return "timeout";
    if (head === "none") return "none";
    return "mate";
  })();

  const moves = status === "mate" ? tokens : [];

  const exactLine = goLines.find((l) => l.startsWith("info string ExactShortest "));
  const mudaaiLine = goLines.find((l) =>
    l.startsWith("info string FutileInterpositionExcluded "),
  );
  const exactShortest = exactLine
    ? exactLine.endsWith("true")
    : status === "mate" && moves.length === 1;
  const futileInterpositionExcluded = mudaaiLine
    ? mudaaiLine.endsWith("true")
    : false;

  const nodesMatch = lastInfo?.match(/\bnodes\s+(\d+)/);
  const timeMatch = lastInfo?.match(/\binfo time\s+(\d+)/) ??
    lastInfo?.match(/\btime\s+(\d+)/);

  return {
    status,
    moves,
    exactShortest,
    futileInterpositionExcluded,
    nodes: nodesMatch ? Number(nodesMatch[1]) : null,
    timeMs: timeMatch ? Number(timeMatch[1]) : null,
    wallMs,
    lastInfo,
  };
}

function parseGameRows(outLines: string[]): GameMateRow[] {
  const rows: GameMateRow[] = [];
  for (const line of outLines) {
    if (line === "END") break;
    if (!line.startsWith("R\t")) continue;
    const parts = line.split("\t");
    if (parts.length < 8) continue;
    const ply = Number(parts[1]);
    const mateStatus = parts[2] as BatchMateStatus;
    const matePlies = mateStatus === "mate" ? Number(parts[3]) : null;
    const mateMoves =
      mateStatus === "mate" && parts[4] ? parts[4].split(" ").filter(Boolean) : [];
    const tsumeroStatus = parts[5] as BatchTsumeroStatus;
    const tsumeroPlies = tsumeroStatus === "mate" ? Number(parts[6]) : null;
    const tsumeroMoves =
      tsumeroStatus === "mate" && parts[7]
        ? parts[7].split(" ").filter(Boolean)
        : [];
    rows.push({
      ply,
      mateStatus,
      matePlies,
      mateMoves,
      tsumeroStatus,
      tsumeroPlies,
      tsumeroMoves,
    });
  }
  return rows;
}

function parseAttemptResult(
  outLines: string[],
  wallMs: number,
): EvalAttemptResult {
  const line = outLines.find((l) => l.startsWith("ATTEMPT\t")) ?? "";
  const parts = line.split("\t");
  const verdict = (parts[1] || "unknown") as AttemptVerdict;
  const rawBestPlies = Number(parts[2] ?? 0);
  const rawAttPlies = Number(parts[3] ?? 0);
  const exactShortest = parts[4] === "1";
  const refutationReply = parts[5]?.trim() ? parts[5].trim() : null;
  const bestMoves = parts[6]?.trim() ? parts[6].trim().split(/\s+/).filter(Boolean) : [];
  const rawRootChecks = parts[7] !== undefined ? Number(parts[7]) : -1;
  const rawAfterChecks = parts[8] !== undefined ? Number(parts[8]) : -1;

  return {
    verdict,
    bestPlies: rawBestPlies > 0 ? rawBestPlies : null,
    attemptPlies: rawAttPlies > 0 ? rawAttPlies : null,
    exactShortest,
    refutationReply,
    bestMoves,
    rootLegalChecks: Number.isFinite(rawRootChecks) && rawRootChecks >= 0 ? rawRootChecks : null,
    afterReplyChecks: Number.isFinite(rawAfterChecks) && rawAfterChecks >= 0 ? rawAfterChecks : null,
    wallMs,
  };
}
