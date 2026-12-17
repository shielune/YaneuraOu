/**
 * Real single-thread WASM + TypeScript loader regression, not a mocked parser.
 *
 * Run: bun script/test_mate_attempt_wasm.ts <yaneuraou.js> <yaneuraou.wasm>
 * Build with YANEURAOU_MATE_ENGINE, EM_PTHREAD=0, EM_ENVIRONMENT=node.
 */
import assert from "node:assert/strict";
import { readFile } from "node:fs/promises";
import { resolve } from "node:path";
import { pathToFileURL } from "node:url";
import { createMateEngine } from "../packages/yaneuraou-wasm-mate-cfworkers/src/index";

const [jsPath, wasmPath] = process.argv.slice(2);
if (!jsPath || !wasmPath) {
  throw new Error("Usage: bun script/test_mate_attempt_wasm.ts <engine.js> <engine.wasm>");
}

const { default: factory } = await import(pathToFileURL(resolve(jsPath)).href);
const engine = await createMateEngine({
  factory,
  wasmBinary: await readFile(wasmPath),
  usiHash: 16,
});

try {
  const sfen = "4k4/9/PPPPPPPPP/9/9/9/9/9/9 b B4L2rb4g4s4n9p 1";
  const req = { sfen, nodesLimit: 4096, strict: true, excludeFutileInterposition: false };
  const best = await engine.solve(req);
  assert.equal(best.status, "mate");
  assert.equal(best.moves.length, 11);
  assert.equal(best.exactShortest, false);
  const attempt = await engine.evalAttempt({ ...req, attemptMove: best.moves[0] });
  assert.equal(attempt.verdict, "unknown");
  assert.equal(attempt.exactShortest, false);
  assert.equal(attempt.bestPlies, 11);
  assert.equal(attempt.attemptPlies, 11);
  assert.deepEqual(attempt.bestMoves, best.moves);
  assert.equal(attempt.refutationReply, null);
  assert.equal(attempt.afterReplyChecks, null);
  assert.ok(attempt.rootLegalChecks !== null && attempt.rootLegalChecks > 0);

  const legacy = await engine.evalAttempt({
    ...req,
    strict: false,
    attemptMove: best.moves[0],
  });
  assert.equal(legacy.verdict, "correct");
  assert.equal(legacy.exactShortest, false);

  const threePly = "3sks3/9/4+P4/9/9/+B8/9/9/9 b S2rb4gs4n4l17p 1";
  const normalized = await engine.solve({
    sfen: threePly,
    nodesLimit: 100000,
    strict: true,
    excludeFutileInterposition: true,
  });
  assert.equal(normalized.status, "mate");
  assert.equal(normalized.moves.length, 3);
  assert.equal(normalized.exactShortest, false);
  // Exercise evalAttempt's strict/exclusion defaults.
  const normalizedAttempt = await engine.evalAttempt({
    sfen: threePly,
    attemptMove: normalized.moves[0],
  });
  assert.equal(normalizedAttempt.verdict, "unknown");
  assert.equal(normalizedAttempt.exactShortest, false);

  const onePly = await engine.evalAttempt({
    sfen: "4k4/2G3G2/9/4S4/4R4/9/9/9/K8 b 3p 1",
    attemptMove: "5d6c",
    nodesLimit: 1,
  });
  assert.equal(onePly.verdict, "correct");
  assert.equal(onePly.exactShortest, true);
  assert.equal(onePly.bestPlies, 1);
  assert.equal(onePly.attemptPlies, 1);
  assert.deepEqual(onePly.bestMoves, ["5d6c"]);

  const slower = await engine.evalAttempt({
    sfen: "4k4/2P4L1/7R1/7R1/6B2/9/9/9/9 b GSnp 1",
    attemptMove: "3e6b+",
    nodesLimit: 256,
    strict: true,
    excludeFutileInterposition: false,
  });
  assert.equal(slower.verdict, "unknown");
  assert.equal(slower.exactShortest, true); // root proof, not candidate proof
  assert.equal(slower.bestPlies, 5);
  assert.equal(slower.attemptPlies, 9);

  console.log("PASS: strict attempt proof regressions through WASM/TypeScript");
} finally {
  engine.dispose();
}
