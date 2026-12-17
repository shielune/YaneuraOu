#include "../../config.h"

#if defined(YANEURAOU_MATE_ENGINE)

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

#include "../../bitboard.h"
#include "../../mate/mate.h"
#include "../../mate/mate_move_picker.h"
#include "../../misc.h"
#include "../../movegen.h"
#include "../../search.h"
#include "../../thread.h"
#include "../../usi.h"

using namespace std;
namespace YaneuraOu {

using namespace Mate::Dfpn;

namespace {

// Solver本体
MateDfpnSolver solver(DfpnSolverType::None);

// Solverの種類(エンジンオプションに使う文字列)
vector<string> solver_list = {"32bitNodeSolver", "64bitNodeSolver"};

// ============================================================================
//  Strict Shortest-Mate + KomoringHeights-Inspired Futile Interposition (無駄合い)
// ============================================================================

enum class MateSolveStatus {
    Mate,
    NoMate,
    Unknown,
};

struct DfpnSolveResult {
    MateSolveStatus status         = MateSolveStatus::Unknown;
    vector<Move>    pv             = {};
    bool            exact_shortest = false;
    bool            mudaai_removed = false;
    u64             nodes_total    = 0;
    bool            out_of_memory  = false;
};

int interpose_piece_cost(PieceType pt) {
    switch (pt) {
        case PAWN:   return 1;
        case LANCE:  return 2;
        case KNIGHT: return 3;
        case SILVER: return 4;
        case GOLD:   return 5;
        case BISHOP: return 6;
        case ROOK:   return 7;
        default:     return 8;
    }
}

char hand_piece_char(PieceType pt, Color c) {
    char ch = '?';
    switch (pt) {
        case ROOK:   ch = 'R'; break;
        case BISHOP: ch = 'B'; break;
        case GOLD:   ch = 'G'; break;
        case SILVER: ch = 'S'; break;
        case KNIGHT: ch = 'N'; break;
        case LANCE:  ch = 'L'; break;
        case PAWN:   ch = 'P'; break;
        default:     return '?';
    }
    return (c == BLACK) ? ch : char(ch - 'A' + 'a');
}

// Build an exact SFEN identical to `pos`, transferring 1 piece of `pt` from `from_color`'s hand
// back to `~from_color`'s hand. Proves mathematically whether a captured interposition piece `pt`
// is NEVER needed (駒余り・無駄合い証明) without mutating internal Position invariants.
string build_sfen_transfer_hand(const Position& pos, Color from_color, PieceType pt) {
    string        s = pos.sfen();
    istringstream iss(s);
    string        board_part, turn_part, hand_part, ply_part;
    iss >> board_part >> turn_part >> hand_part >> ply_part;

    static constexpr PieceType kOrder[7] = {ROOK, BISHOP, GOLD, SILVER, KNIGHT, LANCE, PAWN};
    int                        counts[COLOR_NB][8] = {};
    for (Color c : {BLACK, WHITE}) {
        Hand h = pos.hand_of(c);
        for (PieceType p : kOrder)
            counts[c][p] = hand_count(h, p);
    }

    if (counts[from_color][pt] > 0) {
        counts[from_color][pt]--;
        counts[~from_color][pt]++;
    }

    string new_hand;
    for (Color c : {BLACK, WHITE}) {
        for (PieceType p : kOrder) {
            int n = counts[c][p];
            if (n > 0) {
                if (n > 1)
                    new_hand += to_string(n);
                new_hand += hand_piece_char(p, c);
            }
        }
    }
    if (new_hand.empty())
        new_hand = "-";

    return board_part + " " + turn_part + " " + new_hand + " " + (ply_part.empty() ? "1" : ply_part);
}

string format_pv_str(const vector<Move>& pv) {
    string s = USIEngine::move(pv);
    if (!s.empty() && s[0] == ' ')
        s.erase(0, 1);
    return s;
}

int count_legal_checks_bb(const Position& pos) {
    int cnt = 0;
    if (pos.in_check()) {
        for (const auto m : MoveList<EVASIONS_ALL>(pos)) {
            if (pos.gives_check(m) && pos.legal(m))
                ++cnt;
        }
        return cnt;
    }
    for (const auto m : MoveList<CHECKS_ALL>(pos)) {
        if (pos.legal(m))
            ++cnt;
    }
    return cnt;
}

bool has_any_legal_check(const Position& pos) {
    if (pos.in_check()) {
        for (const auto m : MoveList<EVASIONS_ALL>(pos)) {
            if (pos.gives_check(m) && pos.legal(m))
                return true;
        }
        return false;
    }
    for (const auto m : MoveList<CHECKS_ALL>(pos)) {
        if (pos.legal(m))
            return true;
    }
    return false;
}

// Low-level single df-pn call (O(1) arena reset in MateDfpnSolver, zero TT memset).
DfpnSolveResult run_dfpn_once(const Position& pos, u64 nodes_limit, int depth_limit) {
    DfpnSolveResult r;
    if (!has_any_legal_check(pos)) {
        r.status = MateSolveStatus::NoMate;
        return r;
    }

    if (depth_limit <= 0)
        solver.set_max_game_ply(0);
    else
        solver.set_max_game_ply(pos.game_ply() + depth_limit - 1);

    Move m          = solver.mate_dfpn(pos, nodes_limit);
    r.nodes_total   = solver.get_nodes_searched();
    r.out_of_memory = solver.is_out_of_memory();

    if (m == Move::none()) {
        r.status = MateSolveStatus::Unknown;
    } else if (m == Move::null()) {
        r.status = MateSolveStatus::NoMate;
    } else {
        r.status = MateSolveStatus::Mate;
        r.pv     = solver.get_pv();
        if (r.pv.empty())
            r.pv.push_back(m);
        r.exact_shortest = (r.pv.size() <= 1);
    }
    return r;
}

// Hybrid DepthLimit Step-Down + Odd-Ply Binary Search for strict shortest mate length:
//   1. Unbounded (or user depth_limit) df-pn finds upper bound U = pv.size().
//   2. Fast path: 1 probe at DepthLimit = U - 2. `nomate` immediately proves U is shortest (~90% of cases).
//   3. If a shorter mate exists, odd-ply binary search over [1, 3, ..., newU - 2] in O(log U) calls.
DfpnSolveResult solve_dfpn_strict_core(const Position& pos,
                                       u64             nodes_limit,
                                       int             depth_limit,
                                       bool            strict) {
    DfpnSolveResult res = run_dfpn_once(pos, nodes_limit, depth_limit);
    if (!strict || res.status != MateSolveStatus::Mate)
        return res;

    int hi_odd = int(res.pv.size());
    if (hi_odd <= 1) {
        res.exact_shortest = true;
        return res;
    }

    DfpnSolveResult step = run_dfpn_once(pos, nodes_limit, hi_odd - 2);
    res.nodes_total += step.nodes_total;

    if (step.status == MateSolveStatus::NoMate) {
        res.exact_shortest = true;
        return res;
    }
    if (step.status != MateSolveStatus::Mate || int(step.pv.size()) >= hi_odd) {
        res.exact_shortest = false;
        return res;
    }

    res.pv            = step.pv;
    hi_odd            = int(res.pv.size());
    int lo_idx        = 0;
    int hi_idx        = (hi_odd - 3) / 2;
    int max_disproved = -1;

    while (lo_idx <= hi_idx) {
        int             mid_idx = (lo_idx + hi_idx) / 2;
        int             d       = 2 * mid_idx + 1;
        DfpnSolveResult probe   = run_dfpn_once(pos, nodes_limit, d);
        res.nodes_total += probe.nodes_total;

        if (probe.status == MateSolveStatus::Mate && int(probe.pv.size()) <= d) {
            res.pv = probe.pv;
            hi_odd = int(res.pv.size());
            hi_idx = min(mid_idx - 1, (hi_odd - 3) / 2);
        } else if (probe.status == MateSolveStatus::NoMate) {
            max_disproved = max(max_disproved, d);
            lo_idx        = mid_idx + 1;
        } else {
            break;
        }
    }

    res.exact_shortest = (hi_odd <= 1) || (max_disproved == hi_odd - 2);
    return res;
}

struct PostNodeRes {
    bool         mated          = false;
    bool         mudaai_removed = false;
    vector<Move> pv             = {};
};

PostNodeRes reconstruct_and_node_no_mudaai(Position& pos,
                                           int       max_rem_plies,
                                           u64       sub_nodes,
                                           bool      strict,
                                           u64&      nodes_accum,
                                           int       mudaai_depth = 0);

// Strict tsume-shogi futile drop interposition (無駄合い + 再帰的無駄中合い) proof:
//   - Defender drops piece `pt` onto `sq` strictly between a single sliding checker and king (non-check).
//   - Attacker captures `pt` at `sq` giving check, and STILL mates in <= `non_drop_max_plies`
//     remaining plies WITHOUT EVER USING `pt` (piece transferred back out of attacker's hand).
//   - Recursively excludes chained distant futile mid-interpositions (無駄中合い, e.g. 5d->5c->5b)
//     by evaluating `pos_no_p` through `reconstruct_and_node_no_mudaai(..., mudaai_depth + 1)`.
//     Since each capture strictly shrinks the checker-to-king distance by >= 1 square,
//     recursion is guaranteed to terminate within <= 6 steps.
//   - Effective interpositions (needed piece, mid-interposition that genuinely lengthens mate or exposes
//     the checker, moving interposition, counter-check interposition) are NEVER pruned.
bool is_futile_drop_interposition(Position& pos,
                                  Move      drop_m,
                                  int       non_drop_max_plies,
                                  u64       sub_nodes,
                                  u64&      nodes_accum,
                                  int       mudaai_depth = 0) {
    if (!drop_m.is_drop() || pos.gives_check(drop_m) || mudaai_depth >= 6)
        return false;

    const Color     dfn = pos.side_to_move();
    const Color     att = ~dfn;
    const Square    sq  = drop_m.to_sq();
    const PieceType pt  = drop_m.move_dropped_piece();

    StateInfo si_drop;
    pos.do_move(drop_m, si_drop, false);

    bool futile = false;
    for (const auto& ml : MoveList<CHECKS_ALL>(pos)) {
        Move cap = Move(ml);
        if (cap.is_drop() || cap.to_sq() != sq || !pos.legal(cap))
            continue;

        StateInfo si_cap;
        pos.do_move(cap, si_cap, true);

        string    sfen_no_p = build_sfen_transfer_hand(pos, att, pt);
        Position  pos_no_p;
        StateInfo si_no_p;
        pos_no_p.set(sfen_no_p, &si_no_p);

        // Recursively evaluate `pos_no_p` (defender in check, attacker without `pt`) allowing
        // chained futile mid-interpositions on closer squares to also be proven futile!
        PostNodeRes inner = reconstruct_and_node_no_mudaai(
          pos_no_p, non_drop_max_plies, sub_nodes, false, nodes_accum, mudaai_depth + 1);
        if (inner.mated && int(inner.pv.size()) <= non_drop_max_plies)
            futile = true;

        pos.undo_move(cap);
        if (futile)
            break;
    }

    pos.undo_move(drop_m);
    return futile;
}

PostNodeRes reconstruct_or_node_no_mudaai(Position& pos,
                                          Move      hint_first_move,
                                          int       max_rem_plies,
                                          u64       sub_nodes,
                                          bool      strict,
                                          u64&      nodes_accum,
                                          int       mudaai_depth = 0) {
    PostNodeRes out;
    if (max_rem_plies <= 0 || hint_first_move == Move::none() || !pos.legal(hint_first_move))
        return out;

    StateInfo si;
    pos.do_move(hint_first_move, si, true);
    PostNodeRes child = reconstruct_and_node_no_mudaai(
      pos, max_rem_plies - 1, sub_nodes, strict, nodes_accum, mudaai_depth);
    pos.undo_move(hint_first_move);

    if (child.mated) {
        out.mated          = true;
        out.mudaai_removed = child.mudaai_removed;
        out.pv.push_back(hint_first_move);
        out.pv.insert(out.pv.end(), child.pv.begin(), child.pv.end());
    }
    return out;
}

PostNodeRes reconstruct_and_node_no_mudaai(Position& pos,
                                           int       max_rem_plies,
                                           u64       sub_nodes,
                                           bool      strict,
                                           u64&      nodes_accum,
                                           int       mudaai_depth) {
    PostNodeRes out;
    const Color dfn = pos.side_to_move();

    vector<Move> non_drop_evasions;
    vector<Move> drop_interpositions;

    Bitboard checkers   = pos.checkers();
    Bitboard between_sq = Bitboard(ZERO);
    if (checkers.pop_count() == 1) {
        Bitboard tmp = checkers;
        Square   csq = tmp.pop();
        Square   ksq = pos.square<KING>(dfn);
        if (is_ok(ksq))
            between_sq = between_bb(csq, ksq);
    }

    for (const auto& ml : MoveList<EVASIONS_ALL>(pos)) {
        Move m = Move(ml);
        if (!pos.legal(m))
            continue;
        if (m.is_drop() && !pos.gives_check(m) && (between_sq & m.to_sq()))
            drop_interpositions.push_back(m);
        else
            non_drop_evasions.push_back(m);
    }

    if (non_drop_evasions.empty() && drop_interpositions.empty()) {
        out.mated = true;
        return out;
    }

    // Per-square futility cache: after capturing any non-check drop `pt` on `sq` and transferring
    // `pt` back to defender's hand, `pos_no_p` is bit-for-bit identical for every piece type `pt` on `sq`!
    // Value: 0 = untested, 1 = futile, -1 = not futile.
    int sq_futile_cache[SQ_NB] = {};
    auto check_drop_futile = [&](Move dm, int ref_max_plies) -> bool {
        Square sq = dm.to_sq();
        if (sq_futile_cache[sq] != 0)
            return sq_futile_cache[sq] == 1;
        bool f = is_futile_drop_interposition(
          pos, dm, ref_max_plies, sub_nodes, nodes_accum, mudaai_depth);
        sq_futile_cache[sq] = f ? 1 : -1;
        return f;
    };

    // With max_rem_plies < 2, any non-drop evasion escapes; only 100%-futile drops (incl. chained 無駄中合い) can still be mated.
    if (max_rem_plies < 2) {
        if (!non_drop_evasions.empty())
            return out;
        for (Move dm : drop_interpositions) {
            if (!check_drop_futile(dm, 0))
                return out;
        }
        out.mated          = true;
        out.mudaai_removed = !drop_interpositions.empty();
        return out;
    }

    int          best_len   = -1;
    Move         best_move  = Move::none();
    vector<Move> best_tail;
    bool         any_mudaai = false;

    for (Move em : non_drop_evasions) {
        StateInfo si;
        bool      gives_chk = pos.gives_check(em);
        pos.do_move(em, si, gives_chk);

        DfpnSolveResult sub = solve_dfpn_strict_core(pos, sub_nodes, max_rem_plies - 1, strict);
        nodes_accum += sub.nodes_total;
        if (sub.status != MateSolveStatus::Mate) {
            pos.undo_move(em);
            return out;
        }

        vector<Move> tail = sub.pv;
        if (int(sub.pv.size()) >= 3 && mudaai_depth == 0) {
            PostNodeRes refined = reconstruct_or_node_no_mudaai(
              pos, sub.pv[0], int(sub.pv.size()), sub_nodes, strict, nodes_accum, mudaai_depth);
            if (refined.mated) {
                tail = std::move(refined.pv);
                if (refined.mudaai_removed)
                    any_mudaai = true;
            }
        }
        pos.undo_move(em);

        int len = 1 + int(tail.size());
        if (len > best_len) {
            best_len  = len;
            best_move = em;
            best_tail = std::move(tail);
        }
    }

    int non_drop_max_plies = (best_len < 0) ? 0 : best_len;

    sort(drop_interpositions.begin(), drop_interpositions.end(), [](Move a, Move b) {
        int ca = interpose_piece_cost(a.move_dropped_piece());
        int cb = interpose_piece_cost(b.move_dropped_piece());
        if (ca != cb)
            return ca < cb;
        return a.to_sq() < b.to_sq();
    });

    for (Move dm : drop_interpositions) {
        if (check_drop_futile(dm, non_drop_max_plies)) {
            any_mudaai = true;
            continue;
        }

        StateInfo si;
        pos.do_move(dm, si, false);
        DfpnSolveResult sub = solve_dfpn_strict_core(pos, sub_nodes, max_rem_plies - 1, strict);
        nodes_accum += sub.nodes_total;
        if (sub.status != MateSolveStatus::Mate) {
            pos.undo_move(dm);
            return out;
        }

        vector<Move> tail = sub.pv;
        if (int(sub.pv.size()) >= 3 && mudaai_depth == 0) {
            PostNodeRes refined = reconstruct_or_node_no_mudaai(
              pos, sub.pv[0], int(sub.pv.size()), sub_nodes, strict, nodes_accum, mudaai_depth);
            if (refined.mated) {
                tail = std::move(refined.pv);
                if (refined.mudaai_removed)
                    any_mudaai = true;
            }
        }
        pos.undo_move(dm);

        int len = 1 + int(tail.size());
        if (len > best_len) {
            best_len  = len;
            best_move = dm;
            best_tail = std::move(tail);
        }
    }

    out.mated          = true;
    out.mudaai_removed = any_mudaai;
    if (best_move != Move::none()) {
        out.pv.push_back(best_move);
        out.pv.insert(out.pv.end(), best_tail.begin(), best_tail.end());
    }
    return out;
}

// High-level solver combining:
//   Stage 1: Main df-pn
//   Stage 2: Optional `strict` Hybrid DepthLimit Step-Down + Odd-Ply Binary Search
//   Stage 3: Optional `exclude_futile` Post-Search 無駄合い pruning (for practical <= 19-ply mates)
DfpnSolveResult solve_dfpn_full(Position& pos,
                                u64       nodes_limit,
                                int       depth_limit,
                                bool      strict,
                                bool      exclude_futile) {
    DfpnSolveResult res = solve_dfpn_strict_core(pos, nodes_limit, depth_limit, strict);
    if (!exclude_futile || res.status != MateSolveStatus::Mate || res.pv.empty())
        return res;

    int orig_len = int(res.pv.size());
    // The raw shortest-mate proof does not rule out a shorter line after
    // futility pruning (including on a different first move). Post-Search
    // only proves an upper bound, except when it proves a one-ply mate.
    res.exact_shortest = (orig_len == 1);
    if (orig_len > 19)
        return res;

    u64         sub_nodes = min<u64>(40000, max<u64>(10000, nodes_limit / 4));
    PostNodeRes best_ref =
      reconstruct_or_node_no_mudaai(pos, res.pv[0], orig_len, sub_nodes, strict, res.nodes_total);

    if (strict && best_ref.mated && int(best_ref.pv.size()) >= 3) {
        int          cur_best = int(best_ref.pv.size());
        vector<Move> root_checks;
        if (pos.in_check()) {
            for (const auto& ml : MoveList<EVASIONS_ALL>(pos)) {
                Move m = Move(ml);
                if (m != res.pv[0] && pos.gives_check(m) && pos.legal(m))
                    root_checks.push_back(m);
            }
        } else {
            for (const auto& ml : MoveList<CHECKS_ALL>(pos)) {
                Move m = Move(ml);
                if (m != res.pv[0] && pos.legal(m))
                    root_checks.push_back(m);
            }
        }

        for (Move rc : root_checks) {
            StateInfo si;
            pos.do_move(rc, si, true);
            bool is_sliding_chk = (pos.checkers().pop_count() == 1);
            if (is_sliding_chk) {
                Bitboard tmp = pos.checkers();
                Square   csq = tmp.pop();
                Square   ksq = pos.square<KING>(pos.side_to_move());
                is_sliding_chk = is_ok(ksq) && bool(between_bb(csq, ksq));
            }
            if (!is_sliding_chk) {
                pos.undo_move(rc);
                continue;
            }
            PostNodeRes alt =
              reconstruct_and_node_no_mudaai(pos, cur_best - 2, sub_nodes, strict, res.nodes_total);
            pos.undo_move(rc);

            if (alt.mated && 1 + int(alt.pv.size()) < cur_best) {
                best_ref.mated          = true;
                best_ref.mudaai_removed = best_ref.mudaai_removed || alt.mudaai_removed;
                best_ref.pv.clear();
                best_ref.pv.push_back(rc);
                best_ref.pv.insert(best_ref.pv.end(), alt.pv.begin(), alt.pv.end());
                cur_best = int(best_ref.pv.size());
                if (cur_best <= 1)
                    break;
            }
        }
    }

    if (best_ref.mated && !best_ref.pv.empty()) {
        res.pv             = best_ref.pv;
        res.mudaai_removed = best_ref.mudaai_removed;
        if (res.pv.size() <= 1)
            res.exact_shortest = true;
    }
    return res;
}

}  // namespace

namespace Search {

class YaneuraOuMateWorker: public Worker {
   public:
    YaneuraOuMateWorker(Search::SharedState& sharedState, const Search::ThreadIds& ids) :
        Worker(sharedState, ids) {}

    virtual void clear() override {}

    virtual void start_searching() override {
        u64  nodes_limit    = options["NodesLimit"];
        int  depth_limit    = int(options["DepthLimit"]);
        bool strict         = bool(options["StrictShortest"]);
        bool exclude_futile = bool(options["ExcludeFutileInterposition"]);

        ElapsedTimer time;
        time.reset();

        auto print_pv = [&](u64 nodes_searched, const vector<Move>& cur_pv) {
            auto elapsed = std::max(TimePoint(1), time.elapsed());
            u64  nps     = nodes_searched * 1000 / elapsed;

            sync_cout << "info time " << elapsed << " nodes " << nodes_searched << " nps " << nps
                      << " hashfull " << solver.hashfull() << " pv" << USIEngine::move(cur_pv)
                      << sync_endl;
        };

#if defined(WASM_NO_PTHREAD)
        // スレッドを生成できないWASMビルドでは呼び出し元で同期実行する。
        // std::threadはEM_PTHREAD=0(-fno-exceptions)では生成した瞬間にabortする。
        DfpnSolveResult result =
          solve_dfpn_full(rootPos, nodes_limit, depth_limit, strict, exclude_futile);

        print_pv(result.nodes_total,
                 result.status == MateSolveStatus::Mate ? result.pv : solver.get_current_pv());

        if (result.status == MateSolveStatus::Unknown) {
            if (result.out_of_memory)
                sync_cout << "info string Out Of Memory." << sync_endl;
            else if (nodes_limit && result.nodes_total >= nodes_limit)
                sync_cout << "info string Exceeded NodesLimit." << sync_endl;

            sync_cout << "checkmate none" << sync_endl;
        } else if (result.status == MateSolveStatus::NoMate) {
            sync_cout << "checkmate nomate" << sync_endl;
        } else {
            if (strict)
                sync_cout << "info string ExactShortest " << (result.exact_shortest ? "true" : "false")
                          << sync_endl;
            if (exclude_futile)
                sync_cout << "info string FutileInterpositionExcluded "
                          << (result.mudaai_removed ? "true" : "false") << sync_endl;
            sync_cout << "checkmate" << USIEngine::move(result.pv) << sync_endl;
        }
#else
        TimePoint lastPvOutput = 0;
        TimePoint pvInterval   = options["PvInterval"];
        auto      time_up      = [&]() { return limits.mate && time.elapsed() >= limits.mate; };

        DfpnSolveResult    result;
        mutex              mtx;
        condition_variable cv;
        bool               done = false;

        auto worker_thread = std::thread([&]() {
            result = solve_dfpn_full(rootPos, nodes_limit, depth_limit, strict, exclude_futile);
            {
                lock_guard<mutex> lk(mtx);
                done = true;
            }
            cv.notify_one();
        });

        // condition_variable待機で探索終了と同時に<0.05msで起床（旧Tools::sleep(100)の100ms遅延を撤廃）
        {
            unique_lock<mutex> lk(mtx);
            while (!done && !threads.stop && !time_up()) {
                cv.wait_for(lk, chrono::milliseconds(50), [&]() {
                    return done || threads.stop.load() || time_up();
                });
                if (!done && pvInterval && time.elapsed() > lastPvOutput + pvInterval) {
                    print_pv(solver.get_nodes_searched(), solver.get_current_pv());
                    lastPvOutput = time.elapsed();
                }
            }
        }

        worker_thread.join();

        print_pv(result.nodes_total,
                 result.status == MateSolveStatus::Mate ? result.pv : solver.get_current_pv());

        if (time_up()) {
            sync_cout << "checkmate timeout" << sync_endl;
        } else if (result.status == MateSolveStatus::Unknown) {
            if (result.out_of_memory)
                sync_cout << "info string Out Of Memory." << sync_endl;
            else if (nodes_limit && result.nodes_total >= nodes_limit)
                sync_cout << "info string Exceeded NodesLimit." << sync_endl;

            sync_cout << "checkmate none" << sync_endl;
        } else if (result.status == MateSolveStatus::NoMate) {
            sync_cout << "checkmate nomate" << sync_endl;
        } else {
            if (strict)
                sync_cout << "info string ExactShortest " << (result.exact_shortest ? "true" : "false")
                          << sync_endl;
            if (exclude_futile)
                sync_cout << "info string FutileInterpositionExcluded "
                          << (result.mudaai_removed ? "true" : "false") << sync_endl;
            sync_cout << "checkmate" << USIEngine::move(result.pv) << sync_endl;
        }
#endif
    }
};

class YaneuraOuMateEngine: public Engine {
    virtual std::string get_engine_name() const override { return "YaneuraOuMateEngine"; }

    virtual void isready() override {
        auto solver_type = (string)options["SolverType"];
        if (solver_type == solver_list[0])
            solver.ChangeSolverType(Mate::Dfpn::DfpnSolverType::Node32bit);
        else if (solver_type == solver_list[1])
            solver.ChangeSolverType(Mate::Dfpn::DfpnSolverType::Node64bit);
        else
            solver.ChangeSolverType(Mate::Dfpn::DfpnSolverType::None);

        u64 mem = options["USI_Hash"];
        sync_cout << "info string DfPn memory allocation , USI_Hash = " << mem << " [MB]"
                  << sync_endl;
        solver.alloc(mem);

        Engine::isready();
    }

    virtual void add_options() override {
        Engine::add_options();

        options.add(
          "USI_Hash", Option(1024, 1, MaxHashMB, [this](const Option& o) { return std::nullopt; }));

        options.add("PvInterval", Option(1000, 0, 100000));
        options.add("SolverType", Option(solver_list, solver_list[0]));

        // 厳密最短詰み手数保証（DepthLimitステップダウン＋奇数手二分探索）
        options.add("StrictShortest", Option(false));

        // KomoringHeights式 Post-Search 無駄合い除外
        options.add("ExcludeFutileInterposition", Option(false));
    }

    // USI拡張コマンド"user":
    //   1. `user game <mate_nodes> <threat_mate_nodes> [moves...]`
    //      1局全手数の詰み・詰めろ(パス詰み)を同期一括判定（StrictShortest / ExcludeFutileInterposition 設定に連動）
    //   2. `user solve <nodes> <strict:0|1> <exclude_mudaai:0|1> <sfen...>`
    //      単一局面の厳密最短詰み＋無駄合い除外を同期実行
    //   3. `user eval_attempt <nodes> <strict:0|1> <exclude_mudaai:0|1> <attempt_usi> <sfen...>`
    //      詰将棋のユーザー着手（別解・遠回り・不詰反証・打ち歩詰め・反則・王手でない）を1回で判定
    //      出力: ATTEMPT\t<verdict>\t<best_plies>\t<attempt_plies>\t<exact_shortest>\t<reply_usi>\t<best_pv>\t<root_legal_checks>\t<after_reply_checks>
    //   4. `user legal_moves <sfen...>` / `user legal_checks <sfen...>`
    //      128-bitビットボードによる高速合法手・合法王手列挙
    virtual void user(std::istringstream& is) override {
        std::string subcmd;
        is >> subcmd;

        if (subcmd == "legal_moves" || subcmd == "legal_checks") {
            string sfen;
            getline(is >> ws, sfen);

            Position  pos;
            StateInfo si;
            if (pos.set(sfen, &si).has_value()) {
                sync_cout << (subcmd == "legal_moves" ? "LEGAL\t-1\t" : "CHECKS\t-1\t") << sync_endl;
                return;
            }

            vector<Move> out_moves;
            if (subcmd == "legal_moves") {
                for (const auto m : MoveList<LEGAL_ALL>(pos))
                    out_moves.push_back(Move(m));
                sync_cout << "LEGAL\t" << out_moves.size() << "\t" << format_pv_str(out_moves)
                          << sync_endl;
            } else {
                if (pos.in_check()) {
                    for (const auto m : MoveList<EVASIONS_ALL>(pos)) {
                        if (pos.gives_check(m) && pos.legal(m))
                            out_moves.push_back(Move(m));
                    }
                } else {
                    for (const auto m : MoveList<CHECKS_ALL>(pos)) {
                        if (pos.legal(m))
                            out_moves.push_back(Move(m));
                    }
                }
                sync_cout << "CHECKS\t" << out_moves.size() << "\t" << format_pv_str(out_moves)
                          << sync_endl;
            }
            return;
        }

        if (subcmd == "solve") {
            u64    nodes  = 100000;
            int    strict = 0;
            int    mudaai = 0;
            string sfen;
            is >> nodes >> strict >> mudaai;
            getline(is >> ws, sfen);

            Position  pos;
            StateInfo si;
            if (pos.set(sfen, &si).has_value()) {
                sync_cout << "SOLVE\tinvalid_sfen\t0\t0\t0\t0\t" << sync_endl;
                return;
            }

            DfpnSolveResult res = solve_dfpn_full(pos, nodes, 0, strict != 0, mudaai != 0);
            const char*     st_str =
              res.status == MateSolveStatus::Mate   ? "mate"
              : res.status == MateSolveStatus::NoMate ? "nomate"
                                                      : "unknown";
            int    plies = (res.status == MateSolveStatus::Mate) ? int(res.pv.size()) : 0;
            string pv_s  = (res.status == MateSolveStatus::Mate) ? format_pv_str(res.pv) : "";

            sync_cout << "SOLVE\t" << st_str << "\t" << plies << "\t"
                      << (res.exact_shortest ? 1 : 0) << "\t" << (res.mudaai_removed ? 1 : 0)
                      << "\t" << res.nodes_total << "\t" << pv_s << sync_endl;
            return;
        }

        if (subcmd == "eval_attempt") {
            u64    nodes  = 100000;
            int    strict = 1;
            int    mudaai = 1;
            string attempt_str;
            string sfen;
            is >> nodes >> strict >> mudaai >> attempt_str;
            getline(is >> ws, sfen);

            Position  pos;
            StateInfo si;
            if (pos.set(sfen, &si).has_value()) {
                sync_cout << "ATTEMPT\tinvalid_sfen\t0\t0\t0\t\t\t-1\t-1" << sync_endl;
                return;
            }

            const int       root_checks = count_legal_checks_bb(pos);
            DfpnSolveResult best        = solve_dfpn_full(pos, nodes, 0, strict != 0, mudaai != 0);
            int             best_plies  = (best.status == MateSolveStatus::Mate) ? int(best.pv.size()) : 0;
            string          best_pv_s   = (best.status == MateSolveStatus::Mate) ? format_pv_str(best.pv) : "";
            int             exact_flag  = best.exact_shortest ? 1 : 0;

            Move att_m = USIEngine::to_move(pos, attempt_str);
            if (att_m == Move::none()) {
                if (attempt_str.size() == 4 && attempt_str[0] == 'P' && attempt_str[1] == '*') {
                    int f_idx = attempt_str[2] - '1';
                    int r_idx = attempt_str[3] - 'a';
                    if (f_idx >= 0 && f_idx < 9 && r_idx >= 0 && r_idx < 9) {
                        Square sq = File(f_idx) | Rank(r_idx);
                        Color  us = pos.side_to_move();
                        if (pos.empty(sq) && hand_count(pos.hand_of(us), PAWN) > 0 &&
                            !pos.in_check() && !(pos.pieces(us, PAWN) & file_bb(File(f_idx)))) {
                            Square opp_k    = pos.square<KING>(~us);
                            Square in_front = sq + (us == BLACK ? SQ_U : SQ_D);
                            if (is_ok(opp_k) && in_front == opp_k && !pos.legal_drop(sq)) {
                                sync_cout << "ATTEMPT\tuchifuzume\t" << best_plies << "\t0\t"
                                          << exact_flag << "\t\t" << best_pv_s << "\t"
                                          << root_checks << "\t-1" << sync_endl;
                                return;
                            }
                        }
                    }
                }
                sync_cout << "ATTEMPT\tillegal\t" << best_plies << "\t0\t" << exact_flag << "\t\t"
                          << best_pv_s << "\t" << root_checks << "\t-1" << sync_endl;
                return;
            }

            if (!pos.gives_check(att_m)) {
                sync_cout << "ATTEMPT\tnot_check\t" << best_plies << "\t0\t" << exact_flag << "\t\t"
                          << best_pv_s << "\t" << root_checks << "\t-1" << sync_endl;
                return;
            }

            if (best.status == MateSolveStatus::Mate && !best.pv.empty() && att_m == best.pv[0]) {
                const char* verdict = (strict && !best.exact_shortest) ? "unknown" : "correct";
                sync_cout << "ATTEMPT\t" << verdict << "\t" << best_plies << "\t" << best_plies
                          << "\t" << exact_flag << "\t\t" << best_pv_s << "\t" << root_checks
                          << "\t-1" << sync_endl;
                return;
            }

            StateInfo si_att;
            pos.do_move(att_m, si_att, true);

            const Color  dfn = pos.side_to_move();
            const Square dk  = pos.square<KING>(dfn);

            vector<Move> evasions;
            Bitboard     checkers   = pos.checkers();
            Bitboard     between_sq = Bitboard(ZERO);
            if (checkers.pop_count() == 1 && is_ok(dk)) {
                Bitboard tmp = checkers;
                between_sq   = between_bb(tmp.pop(), dk);
            }

            for (const auto& ml : MoveList<EVASIONS_ALL>(pos)) {
                Move em = Move(ml);
                if (pos.legal(em))
                    evasions.push_back(em);
            }

            // A direct (or fully futility-pruned) one-ply mate itself proves
            // the root minimum, even if the initial search ran out of nodes.
            auto emit_one_ply = [&]() {
                const char* verdict = "also_mates";
                if (best_plies != 1) {
                    verdict    = "correct";
                    best_plies = 1;
                    best_pv_s  = USIEngine::move(att_m);
                }
                sync_cout << "ATTEMPT\t" << verdict << "\t" << best_plies << "\t1\t1\t\t"
                          << best_pv_s << "\t" << root_checks << "\t-1" << sync_endl;
            };

            if (evasions.empty()) {
                pos.undo_move(att_m);
                emit_one_ply();
                return;
            }

            auto can_prune = [&](Move em) {
                return mudaai && em.is_drop() && !pos.gives_check(em) && (between_sq & em.to_sq());
            };

            Square att_to = att_m.to_sq();
            sort(evasions.begin(), evasions.end(), [&](Move a, Move b) {
                auto prio = [&](Move m) {
                    // As in Post-Search, establish the non-interposition
                    // reference before considering any droppable interposition.
                    if (can_prune(m))
                        return 4;
                    if (!m.is_drop() && m.to_sq() == att_to)
                        return (m.from_sq() != dk) ? 0 : 1;
                    if (!m.is_drop() && m.from_sq() == dk)
                        return 2;
                    return 3;
                };
                return prio(a) < prio(b);
            });

            Move refute_move        = Move::none();
            int  after_reply_checks = -1;
            bool any_unknown        = false;
            int  worst_plies        = 0;  // proven upper bound for the candidate
            int  lower_bound        = 1;
            int  non_drop_max_plies = 0;
            u64  sub_nodes          = min<u64>(40000, max<u64>(10000, nodes / 4));
            u64  pruning_nodes      = 0;

            for (Move em : evasions) {
                const bool may_be_futile = can_prune(em);
                // Try the same futility proof as Post-Search before doing a
                // full DFPN search for this reply. The reference is fixed:
                // effective drops must not raise the pruning threshold.
                if (may_be_futile &&
                    is_futile_drop_interposition(pos, em, non_drop_max_plies, sub_nodes,
                                                  pruning_nodes))
                    continue;

                StateInfo si_em;
                bool      em_chk = pos.gives_check(em);
                pos.do_move(em, si_em, em_chk);

                DfpnSolveResult sub = solve_dfpn_full(pos, nodes, 0, strict != 0, mudaai != 0);

                if (sub.status == MateSolveStatus::NoMate) {
                    refute_move        = em;
                    after_reply_checks = count_legal_checks_bb(pos);
                    pos.undo_move(em);
                    break;
                }
                pos.undo_move(em);

                if (sub.status == MateSolveStatus::Unknown) {
                    any_unknown = true;
                } else {
                    int total_p = 2 + int(sub.pv.size());
                    worst_plies = max(worst_plies, total_p);

                    if (!may_be_futile) {
                        non_drop_max_plies = max(non_drop_max_plies, total_p - 1);
                        // A retained reply needs at least another attacker
                        // move. An exact sub-search can prove a stronger lower
                        // bound; an upper bound alone cannot prove a slow mate.
                        lower_bound = max(lower_bound, sub.exact_shortest ? total_p : 3);
                    }
                    // Failure to prove a drop futile is not proof that it is
                    // effective, so it cannot contribute to the lower bound.
                }
            }

            pos.undo_move(att_m);

            if (refute_move != Move::none()) {
                string rep_s = USIEngine::move(refute_move);
                sync_cout << "ATTEMPT\tproven_nomate\t" << best_plies << "\t0\t" << exact_flag
                          << "\t" << rep_s << "\t" << best_pv_s << "\t" << root_checks << "\t"
                          << after_reply_checks << sync_endl;
            } else if (any_unknown) {
                sync_cout << "ATTEMPT\tunknown\t" << best_plies << "\t0\t" << exact_flag << "\t\t"
                          << best_pv_s << "\t" << root_checks << "\t-1" << sync_endl;
            } else {
                int att_p = max(1, worst_plies);
                if (att_p == 1) {
                    emit_one_ply();
                    return;
                }

                const char* verdict = "unknown";
                if (!strict)
                    verdict = (best_plies > 0 && att_p > best_plies) ? "slower_mate" : "also_mates";
                else if (best.exact_shortest) {
                    // The root minimum is a lower bound for every candidate.
                    // Matching it with a proven upper bound suffices.
                    if (att_p == best_plies)
                        verdict = "also_mates";
                    else if (lower_bound > best_plies)
                        verdict = "slower_mate";
                }
                sync_cout << "ATTEMPT\t" << verdict << "\t" << best_plies << "\t" << att_p << "\t"
                          << exact_flag << "\t\t" << best_pv_s << "\t" << root_checks << "\t-1"
                          << sync_endl;
            }
            return;
        }

        if (subcmd != "game") {
            sync_cout << "UserEngine::user_cmd" << sync_endl;
            return;
        }

        u64 mate_nodes    = 0;
        u64 tsumero_nodes = 0;
        is >> mate_nodes >> tsumero_nodes;

        std::vector<std::string> moves;
        std::string              tok;
        while (is >> tok)
            moves.push_back(tok);

        const bool strict         = bool(options["StrictShortest"]);
        const bool exclude_futile = bool(options["ExcludeFutileInterposition"]);
        solver.set_max_game_ply(0);

        struct SolveOutcome {
            const char* status;
            int         plies;
            std::string pv;
        };

        auto solve_pos = [&](Position& p, u64 limit) -> SolveOutcome {
            if (limit == 0)
                return {"unknown", 0, ""};

            DfpnSolveResult res = solve_dfpn_full(p, limit, 0, strict, exclude_futile);
            if (res.status == MateSolveStatus::Unknown)
                return {"unknown", 0, ""};
            if (res.status == MateSolveStatus::NoMate)
                return {"nomate", 0, ""};

            return {"mate", static_cast<int>(res.pv.size()), format_pv_str(res.pv)};
        };

        Position              pos;
        std::deque<StateInfo> states(1);
        pos.set_hirate(&states.back());

        auto emit_ply = [&](int ply) {
            auto mres = solve_pos(pos, mate_nodes);

            SolveOutcome tres = {"in_check", 0, ""};
            if (!pos.in_check()) {
                if (tsumero_nodes == 0) {
                    tres = {"unknown", 0, ""};
                } else {
                    StateInfo null_st;
                    pos.do_null_move(null_st);
                    tres = solve_pos(pos, tsumero_nodes);
                    pos.undo_null_move();
                }
            }

            sync_cout << "R\t" << ply << "\t" << mres.status << "\t" << mres.plies << "\t"
                      << mres.pv << "\t" << tres.status << "\t" << tres.plies << "\t" << tres.pv
                      << sync_endl;
        };

        emit_ply(0);
        for (size_t i = 0; i < moves.size(); ++i) {
            Move m = USIEngine::to_move(pos, moves[i]);
            if (m == Move::none() || !pos.pseudo_legal_s<true>(m) || !pos.legal(m)) {
                sync_cout << "R\t" << (i + 1) << "\tfoul\t0\t\tfoul\t0\t" << sync_endl;
                break;
            }
            states.emplace_back();
            pos.do_move(m, states.back());
            emit_ply(static_cast<int>(i + 1));
        }

        sync_cout << "END" << sync_endl;
    }

    virtual void resize_threads() override {
        threads.wait_for_search_finished();

        auto worker_factory = [&](Search::SharedState& sharedState, const Search::ThreadIds& ids) {
            auto p = make_unique_large_page<Search::YaneuraOuMateWorker>(sharedState, ids);
            return LargePagePtr<Worker>(p.release());
        };

        threads.set(numaContext.get_numa_config(), {options, threads, tt, sharedHists},
                    updateContext, options["Threads"], worker_factory);

        threads.ensure_network_replicated();
    }
};
}  // namespace Search

namespace Eval {
void add_options(OptionsMap& options, ThreadPool& threads) {}
}  // namespace Eval
}  // namespace YaneuraOu

using namespace YaneuraOu;

namespace {

void engine_main() {
    auto engine = std::make_unique<Search::YaneuraOuMateEngine>();
    auto usi    = std::make_unique<USIEngine>();
    usi->set_engine(*engine);
    usi->enqueue_startup_commands(CommandLine::g);

    usi->loop();

#if defined(__EMSCRIPTEN__)
    // yaneuraou.wasm: loop()は即returnするので、ここで解体させない。
    wasm_retain_engine(engine, usi);
#endif
}

static EngineFuncRegister r(engine_main, "YaneuraOuMateEngine", 0);

}  // namespace

#endif  // YANEURAOU_MATE_ENGINE
