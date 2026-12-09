#include "../../config.h"

#if defined(YANEURAOU_MATE_ENGINE)

#include <deque>
#include <sstream>

#include "../../usi.h"
#include "../../search.h"
#include "../../thread.h"
#include "../../misc.h"
#include "../../movegen.h"
#include "../../mate/mate.h"

using namespace std;
namespace YaneuraOu {

using namespace Mate::Dfpn;

namespace {
// Solver本体
MateDfpnSolver solver(DfpnSolverType::None);

// Solverの種類(エンジンオプションに使う文字列)
vector<string> solver_list = {"32bitNodeSolver", "64bitNodeSolver"};
}

namespace Search {

class YaneuraOuMateWorker: public Worker {
   public:
    YaneuraOuMateWorker(Search::SharedState& sharedState,
					 const Search::ThreadIds& ids) :
        // 基底classのconstructorの呼び出し
        Worker(sharedState, ids) {}

    // このworker(探索用の1つのスレッド)の初期化
    // 📝 これは、"usinewgame"のタイミングで、すべての探索スレッド(エンジンオプションの"Threads"で決まる)に対して呼び出される。
    virtual void clear() override {}
	
    // Workerによる探索の開始
    // 📝　メインスレッドに対して呼び出される。
    //     そのあと非メインスレッドに対してstart_searching()を呼び出すのは、threads.start_searching()を呼び出すと良い。
    virtual void start_searching() override {
        // 思考エンジンからの返し値
        // 詰将棋ルーチンからMove::resign()が返ってくることはないので、この値が変化していたら返し値があったことを意味する。
        atomic<Move> move = Move::resign();

        // 探索ノード数制限
        u64 nodes_limit = options["NodesLimit"];

		// 探索深さ制限
        int depth_limit = int(options["DepthLimit"]);
        if (depth_limit == 0)
			// 探索深さの制限なし。
            solver.set_max_game_ply(0);
        else
			// 探索深さは現在のgame_ply + DepthLimit - 1の値
			solver.set_max_game_ply(rootPos.game_ply() + depth_limit - 1);

#if defined(WASM_NO_PTHREAD)
        // スレッドを生成できないWASMビルドでは呼び出し元で同期実行する。
        // std::threadはEM_PTHREAD=0(-fno-exceptions)では生成した瞬間にabortする。
        ElapsedTimer time;
        time.reset();

        move = solver.mate_dfpn(rootPos, nodes_limit);

        auto elapsed        = std::max(TimePoint(1), time.elapsed());
        u64  nodes_searched = solver.get_nodes_searched();
        u64  nps            = nodes_searched * 1000 / elapsed;

        sync_cout << "info time " << elapsed << " nodes " << nodes_searched << " nps " << nps
                  << " hashfull " << solver.hashfull() << " pv"
                  << USIEngine::move(solver.get_current_pv()) << sync_endl;

        if (move.load() == Move::none())
        {
            if (solver.is_out_of_memory())
                sync_cout << "info string Out Of Memory." << sync_endl;
            else if (nodes_limit && solver.get_nodes_searched() >= nodes_limit)
                sync_cout << "info string Exceeded NodesLimit." << sync_endl;

            sync_cout << "checkmate none" << sync_endl;  // 不明
        }
        else if (move.load() == Move::null())
        {
            // 不詰が証明された
            sync_cout << "checkmate nomate" << sync_endl;
        }
        else
        {
            auto pv = solver.get_pv();
            sync_cout << "checkmate" << USIEngine::move(pv) << sync_endl;
        }
#else
        // 詰将棋の探索用スレッド
        auto thread = std::thread([&]() { move = solver.mate_dfpn(rootPos, nodes_limit); });

        ElapsedTimer time;
        time.reset();                                    // 探索開始からの経過時間を記録しておく。
        TimePoint lastPvOutput = 0;                      // 前回のPV出力時刻
        TimePoint pvInterval   = options["PvInterval"];  // PV出力間隔

        // 読み筋の出力するヘルパ
        auto print_pv = [&]() {
            // 経過時間は0になりうる。詰みがすぐ見つかると下の待機ループに一度も入らず、
            // thread.join()のあとの「最後に必ず1回」の出力がここへ到達するため。
            // 0のまま割ると整数のゼロ除算になり、WASMビルドでは
            // RuntimeError: divide by zero で探索スレッドごと落ちる。
            // yaneuraou-search.cppのnps算出と同じく、1で下限を張る。
            auto elapsed        = std::max(TimePoint(1), time.elapsed());
            u64  nodes_searched = solver.get_nodes_searched();

            // nps算出
            u64 nps = nodes_searched * 1000 / elapsed;

            sync_cout << "info time " << elapsed << " nodes " << nodes_searched << " nps " << nps
                      << " hashfull " << solver.hashfull() << " pv"
                      << USIEngine::move(solver.get_current_pv()) << sync_endl;
        };


        // 時間切れ判定するヘルパ
        // 将棋ではgo mateのあとmateに使う秒数が入ってきている。
        auto time_up = [&]() { return limits.mate && time.elapsed() >= limits.mate; };

        // 探索の終了を待つ
        while (!threads.stop && !time_up() && move.load() == Move::resign())
        {
            Tools::sleep(100);

            auto elapsed = time.elapsed();
            if (pvInterval && elapsed > lastPvOutput + pvInterval)
            {
                print_pv();
                lastPvOutput = time.elapsed();
            }
        }

        thread.join();

        // 最後に必ず1回PVを出力する。
        print_pv();

        if (time_up())
        {
            sync_cout << "checkmate timeout" << sync_endl;
        }
        else if (move.load() == Move::none())
        {
            if (solver.is_out_of_memory())
                sync_cout << "info string Out Of Memory." << sync_endl;
            else if (nodes_limit && solver.get_nodes_searched() >= nodes_limit)
                sync_cout << "info string Exceeded NodesLimit." << sync_endl;

            sync_cout << "checkmate none" << sync_endl;  // 不明
        }
        else if (move.load() == Move::null())
        {
            // 不詰が証明された
            sync_cout << "checkmate nomate" << sync_endl;
        }
        else
        {
            auto pv = solver.get_pv();
            sync_cout << "checkmate" << USIEngine::move(pv) << sync_endl;
        }
#endif
    }
};

class YaneuraOuMateEngine: public Engine {
    // エンジン名
    virtual std::string get_engine_name() const override { return "YaneuraOuMateEngine"; }

    // "isready"のタイミングのcallback。時間のかかる初期化処理はここで行う。
    virtual void isready() override {
        // Sovler種別
        auto solver_type = (string) options["SolverType"];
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

        // Engine classのisready()でスレッド数の反映処理などがあるので、そちらに委譲してやる。
        Engine::isready();
    }

    // エンジンに追加オプションを設定したいときは、この関数を定義する。
    virtual void add_options() override {
        // 基底classのadd_options()を呼び出して"Threads", "NumaPolicy"など基本的なオプションを生やす。
        Engine::add_options();

        // 置換表のサイズ。[MB]で指定。
        options.add(  //
          "USI_Hash", Option(1024, 1, MaxHashMB, [this](const Option& o) {
              // set_tt_size();
              // ⇨  どうせisready()で確保するので、handlerを呼び出して反映させる必要はない。
              return std::nullopt;
          }));

        //  PVの出力の抑制のために前回出力時間からの間隔を指定できる。
        //  0なら出力なし。
        options.add("PvInterval", Option(1000, 0, 100000));

        options.add("SolverType", Option(solver_list, solver_list[0]));

		// 詰みの手数制限。0を指定すると手数制限なし。
		// 💡 UCIだと"go mate [手数]"だが、USIでは"go mate [秒数]"なので
		//    手数は別途オプションを設定しないといけない。
        //options.add("DepthLimit", Option(0, 0, 100000));
		// 📝 Engine classですでに追加されている。

        // 探索ノード制限。0なら無制限。
        //options.add("NodesLimit", Option(0, 0, INT64_MAX));
		// 📝 Engine.add_options()ですでに追加されている。
    }

    // USI拡張コマンド"user"が送られてくるとこの関数が呼び出される。
    // `user game <mate_nodes> <tsumero_nodes> [moves...]` で1局全手数の詰み・詰めろ(パス詰み)を同期一括判定する。
    virtual void user(std::istringstream& is) override {
        std::string subcmd;
        is >> subcmd;
        if (subcmd != "game")
        {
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

        solver.set_max_game_ply(0);

        struct SolveOutcome {
            const char* status;
            int         plies;
            std::string pv;
        };

        auto format_pv = [](const std::vector<Move>& pv) -> std::string {
            std::string s = USIEngine::move(pv);
            if (!s.empty() && s[0] == ' ')
                s.erase(0, 1);
            return s;
        };

        auto solve_pos = [&](Position& p, u64 limit) -> SolveOutcome {
            if (limit == 0)
                return {"unknown", 0, ""};

            // 合法王手が1つもなければ即座に不詰(nomate)が確定する。
            bool has_legal_check = false;
            for (const auto m : MoveList<CHECKS_ALL>(p))
            {
                if (p.legal(m))
                {
                    has_legal_check = true;
                    break;
                }
            }
            if (!has_legal_check)
                return {"nomate", 0, ""};

            Move r = solver.mate_dfpn(p, limit);
            if (r == Move::none())
                return {"unknown", 0, ""};
            if (r == Move::null())
                return {"nomate", 0, ""};

            auto pv = solver.get_pv();
            return {"mate", static_cast<int>(pv.size()), format_pv(pv)};
        };

        Position              pos;
        std::deque<StateInfo> states(1);
        pos.set_hirate(&states.back());

        auto emit_ply = [&](int ply) {
            auto mres = solve_pos(pos, mate_nodes);

            SolveOutcome tres = {"in_check", 0, ""};
            if (!pos.in_check())
            {
                if (tsumero_nodes == 0)
                {
                    tres = {"unknown", 0, ""};
                }
                else
                {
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
        for (size_t i = 0; i < moves.size(); ++i)
        {
            Move m = USIEngine::to_move(pos, moves[i]);
            if (m == Move::none() || !pos.pseudo_legal_s<true>(m) || !pos.legal(m))
            {
                sync_cout << "R\t" << (i + 1) << "\tfoul\t0\t\tfoul\t0\t" << sync_endl;
                break;
            }
            states.emplace_back();
            pos.do_move(m, states.back());
            emit_ply(static_cast<int>(i + 1));
        }

        sync_cout << "END" << sync_endl;
    }

    // スレッド数を反映させる関数
    virtual void resize_threads() override {
        // 💡 Engine::resize_threads()を参考に書くと良いでしょう。

        // 📌 探索の終了を待つ
        threads.wait_for_search_finished();

        // 📌 スレッド数のリサイズ

        // 💡　難しいことは考えずにコピペして使ってください。"Search::UserWorker"と書いてあるところに、
        //      あなたの作成したWorker派生classの名前を書きます。
		auto worker_factory = [&](Search::SharedState& sharedState,
								  const Search::ThreadIds& ids)
		{

			auto p = make_unique_large_page<Search::YaneuraOuMateWorker>(
				// Worker基底classが渡して欲しいもの。
                sharedState, ids
			);

			return LargePagePtr<Worker>(p.release());  // Worker* に upcast
		};

        threads.set(numaContext.get_numa_config(), {options, threads, tt, sharedHists /*, networks*/ },
					updateContext, options["Threads"], worker_factory);

        // 📌 NUMAの設定

        // スレッドの用いる評価関数パラメーターが正しいNUMAに属するようにする
        threads.ensure_network_replicated();
    }
};
} // namespace Search

namespace Eval {
/*
	📓 StateInfo classの旧メンバーを用いているので、
        USE_CLASSIC_EVALをdefineせざるを得ない。

		これをdefineすると、初期化のためのEval::add_options()を
		用意しなければならない。

		しかしYaneuraOuWorker::add_options()でエンジンオプションの
		追加をしているので、空のEval::add_options()を用意しておく。
*/
void add_options(OptionsMap& options, ThreadPool& threads) {}

} // namespace Eval
} // namespace YaneuraOu

using namespace YaneuraOu;

namespace {

	// 自作のエンジンのentry point
	void engine_main()
	{
		// ここで作ったエンジン
		auto engine = std::make_unique<Search::YaneuraOuMateEngine>();

		// USIコマンドの応答部
		auto usi = std::make_unique<USIEngine>();
		usi->set_engine(*engine);  // エンジン実装を差し替える。
		usi->enqueue_startup_commands(CommandLine::g);

		// USIコマンドの応答のためのループ
		usi->loop();

		#if defined(__EMSCRIPTEN__)
		// yaneuraou.wasm: loop()は即returnするので、ここで解体させない。
		wasm_retain_engine(engine, usi);
		#endif
	}

	// このentry pointを登録しておく。
	static EngineFuncRegister r(engine_main, "YaneuraOuMateEngine", 0);

} // namespace

#endif // YANEURAOU_MATE_ENGINE
