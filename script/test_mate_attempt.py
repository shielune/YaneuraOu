"""Native mate-engine regressions for user solve / user eval_attempt.

Build: make -C source YaneuraOu-by-gcc YANEURAOU_EDITION=YANEURAOU_MATE_ENGINE TARGET_CPU=APPLEM1
Run:   python3 script/test_mate_attempt.py source/YaneuraOu-by-gcc
"""
import argparse
import subprocess
import unittest
from pathlib import Path


# Existing tsume fixtures from source/testcmd/mate_test_cmd.cpp.
BUDGET_LIMITED = "4k4/9/PPPPPPPPP/9/9/9/9/9/9 b B4L2rb4g4s4n9p 1"
THREE_PLY = "3sks3/9/4+P4/9/9/+B8/9/9/9 b S2rb4gs4n4l17p 1"

# The king is boxed in by the golds and bishop. A distant rook check
# can be prolonged by pawn interpositions, unlike R*5b.
FUTILE = "4k4/2G3G2/5B3/9/9/9/9/9/K8 b R3p 1"
REFUTABLE = "4k4/9/9/9/9/9/9/9/K8 b R 1"

# A distant discovered check can become a one-ply mate after futility
# pruning. The root search runs out of nodes at the budget used below.
DISCOVERED = "4k4/2G3G2/9/4S4/4R4/9/9/9/K8 b 3p 1"

# The root minimum is five plies, but the candidate's upper bound is nine
# at 256 nodes. Its length is not proven until a larger budget is used.
SLOWER_UNPROVEN = "4k4/2P4L1/7R1/7R1/6B2/9/9/9/9 b GSnp 1"
ALTERNATIVE_UNPROVEN = "3sks3/9/4+P4/9/9/+B8/9/9/9 b Gp 1"


class MateAttemptTests(unittest.TestCase):
    def query(self, command, prefix):
        result = subprocess.run(
            [self.engine],
            input="usi\nsetoption name USI_Hash value 16\n"
                  "setoption name Threads value 1\nisready\n"
                  + command + "\nquit\n",
            text=True,
            capture_output=True,
            check=True,
            timeout=30,
        )
        rows = [line.split("\t") for line in result.stdout.splitlines()
                if line.startswith(prefix + "\t")]
        self.assertEqual(len(rows), 1, result.stdout)
        return rows[0]

    def solve(self, sfen, nodes=100000, strict=1, mudaai=0):
        row = self.query(f"user solve {nodes} {strict} {mudaai} {sfen}", "SOLVE")
        self.assertEqual(len(row), 7)
        return row

    def attempt(self, sfen, move, nodes=100000, strict=1, mudaai=0):
        row = self.query(
            f"user eval_attempt {nodes} {strict} {mudaai} {move} {sfen}", "ATTEMPT"
        )
        self.assertEqual(len(row), 9)
        return row

    def test_strict_same_pv_without_shortest_proof_is_unknown(self):
        best = self.solve(BUDGET_LIMITED, nodes=4096)
        self.assertEqual(best[1:4], ["mate", "11", "0"])
        move = best[6].split()[0]
        attempt = self.attempt(BUDGET_LIMITED, move, nodes=4096)
        self.assertEqual(attempt[1:5], ["unknown", "11", "11", "0"])
        self.assertEqual(attempt[6], best[6])

    def test_proven_shortest_same_pv_is_correct(self):
        best = self.solve(THREE_PLY)
        self.assertEqual(best[1:4], ["mate", "3", "1"])
        attempt = self.attempt(THREE_PLY, best[6].split()[0])
        self.assertEqual(attempt[1:5], ["correct", "3", "3", "1"])

    def test_non_strict_same_pv_preserves_legacy_verdict(self):
        best = self.solve(BUDGET_LIMITED, nodes=4096, strict=0)
        self.assertEqual(best[1:4], ["mate", "11", "0"])
        attempt = self.attempt(
            BUDGET_LIMITED, best[6].split()[0], nodes=4096, strict=0
        )
        self.assertEqual(attempt[1:5], ["correct", "11", "11", "0"])

    def test_raw_shortest_proof_does_not_certify_normalized_metric(self):
        best = self.solve(THREE_PLY, mudaai=1)
        self.assertEqual(best[1:4], ["mate", "3", "0"])
        attempt = self.attempt(THREE_PLY, best[6].split()[0], mudaai=1)
        self.assertEqual(attempt[1:5], ["unknown", "3", "3", "0"])

    def test_one_ply_alternative_is_shortest(self):
        best = self.solve(FUTILE)
        self.assertEqual(best[1:4], ["mate", "1", "1"])
        # Either immediate rook check can be selected as the representative.
        move = "R*5b" if best[6] != "R*5b" else "R*4a"
        self.assertEqual(self.attempt(FUTILE, move)[1:5],
                         ["also_mates", "1", "1", "1"])

    def test_interposition_changes_candidate_length_only_when_excluded(self):
        self.assertEqual(self.attempt(FUTILE, "R*5d")[1:5],
                         ["slower_mate", "1", "3", "1"])
        # Exclusion proof must work even with a tight raw DFPN budget.
        self.assertEqual(self.attempt(FUTILE, "R*5d", nodes=1, mudaai=1)[1:5],
                         ["also_mates", "1", "1", "1"])

    def test_alternative_with_unproven_root_minimum_is_unknown(self):
        attempt = self.attempt(ALTERNATIVE_UNPROVEN, "9f5b", nodes=8)
        self.assertEqual(attempt[1:5], ["unknown", "3", "3", "0"])

    def test_candidate_upper_bound_is_not_proof_of_slower_mate(self):
        attempt = self.attempt(SLOWER_UNPROVEN, "3e6b+", nodes=256)
        self.assertEqual(attempt[1:5], ["unknown", "5", "9", "1"])
        larger_budget = self.attempt(SLOWER_UNPROVEN, "3e6b+", nodes=100000)
        self.assertEqual(larger_budget[1:5], ["slower_mate", "5", "7", "1"])

    def test_proven_mate_with_no_root_solution_is_unknown_in_strict_mode(self):
        attempt = self.attempt(DISCOVERED, "5d6c", nodes=1)
        self.assertEqual(attempt[1:5], ["unknown", "0", "3", "0"])

    def test_normalized_one_ply_proves_root_minimum_even_when_search_exhausted(self):
        best = self.solve(DISCOVERED, nodes=1, mudaai=1)
        self.assertEqual(best[1:4], ["unknown", "0", "0"])
        attempt = self.attempt(DISCOVERED, "5d6c", nodes=1, mudaai=1)
        self.assertEqual(attempt[1:5], ["correct", "1", "1", "1"])
        self.assertEqual(attempt[6], "5d6c")

    def test_refuted_attempt_remains_proven_nomate(self):
        attempt = self.attempt(REFUTABLE, "R*5b")
        self.assertEqual(attempt[1], "proven_nomate")
        self.assertEqual(attempt[3], "0")
        self.assertEqual(attempt[5], "5a5b")
        self.assertEqual(attempt[8], "0")

    def test_effective_interposition_is_not_pruned(self):
        # The rook cannot mate merely by capturing the interposed pawn.
        sfen = "3lkl3/3p1p3/9/9/9/9/9/9/K8 b Rp 1"
        for mudaai in (0, 1):
            with self.subTest(mudaai=mudaai):
                attempt = self.attempt(sfen, "R*5d", mudaai=mudaai)
                self.assertEqual(attempt[1], "proven_nomate")
                self.assertEqual(attempt[5], "P*5b")

    def test_non_check_stays_non_check(self):
        self.assertEqual(self.attempt(REFUTABLE, "R*1i")[1], "not_check")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("engine", type=Path)
    args, remaining = parser.parse_known_args()
    MateAttemptTests.engine = str(args.engine.resolve())
    unittest.main(argv=[__file__, *remaining])
