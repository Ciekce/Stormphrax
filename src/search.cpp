/*
 * Stormphrax, a UCI chess engine
 * Copyright (C) 2026 Ciekce
 *
 * Stormphrax is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * Stormphrax is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with Stormphrax. If not, see <https://www.gnu.org/licenses/>.
 */

#include "search.h"

#include <algorithm>
#include <unordered_map>

#include "../3rdparty/pyrrhic/tbprobe.h"
#include "opts.h"
#include "see.h"
#include "uci/uci.h"
#include "util/numa/numa.h" // iei
#include "wdl.h"

namespace stormphrax::search {
    using namespace stormphrax::tunable;

    using util::Instant;

    namespace {
        constexpr f64 kWidenReportDelay = 1.0;
        constexpr f64 kMultipvVerboseDelay = 1.0;
        constexpr f64 kCurrmoveReportDelay = 2.5;

        // [improving][clamped depth]
        constexpr auto kLmpTable = [] {
            util::MultiArray<i32, 2, 16> result{};

            for (i32 improving = 0; improving < 2; ++improving) {
                for (i32 depth = 0; depth < 16; ++depth) {
                    result[improving][depth] = (3 + depth * depth) / (2 - improving);
                }
            }

            return result;
        }();

        [[nodiscard]] constexpr Score drawScore(usize nodes) {
            return 2 - static_cast<Score>(nodes % 4);
        }
    } // namespace

    Searcher::Searcher(usize ttSizeMib) :
            m_ttable{ttSizeMib}, m_startTime{Instant::now()} {
        m_threadData.resize(1);
        m_threads.emplace_back([this] { run(0); });
        m_initBarrier.arriveAndWait();
        m_rootMoves.reserve(kDefaultMoveListCapacity);
    }

    void Searcher::newGame() {
        // Finalisation (init) clears the TT, so don't clear it twice
        if (!m_ttable.finalize()) {
            m_ttable.clear();
        }

        for (i32 numaNode = 0; numaNode < numa::nodeCount(); ++numaNode) {
            m_corrhists.get(numaNode)->clear();
        }

        for (auto& thread : m_threadData) {
            thread->history.clear();
        }
    }

    void Searcher::ensureReady() {
        m_ttable.finalize();
    }

    void Searcher::startSearch(
        const Position& pos,
        std::span<const u64> keyHistory,
        Instant startTime,
        std::span<Move> moves,
        bool infinite
    ) {
        if (!m_limiter) {
            eprintln("missing limiter");
            return;
        }

        const auto initStart = Instant::now();

        if (m_ttable.finalize()) {
            const auto initTime = initStart.elapsed();
            println(
                "info string No ucinewgame or isready before go, lost {} ms to TT initialization",
                static_cast<u32>(initTime * 1000.0)
            );
        }

        m_resetBarrier.arriveAndWait();

        m_infinite = infinite;
        m_probeWdl = !g_opts.syzygyProbeRootOnly;

        m_rootMoves.clear();

        if (!moves.empty()) {
            for (const auto move : moves) {
                m_rootMoves.emplace_back(move);
            }

            m_rootMoveCount = moves.size();
        } else {
            populateDefaultRootMoves(pos);

            if (m_rootMoves.empty()) {
                println("info string no legal moves");
                return;
            }
        }

        assert(!m_rootMoves.empty());

        rankTbMoves(pos, keyHistory);

        m_multiPv = std::min<u32>(g_opts.multiPv, m_rootMoves.size());

        if (g_opts.multiPv == 1) {
            u32 rootMoveCount{};

            for (const auto& rootMove : m_rootMoves) {
                if (rootMove.tbRank < m_rootMoves[0].tbRank) {
                    break;
                }
                ++rootMoveCount;
            }

            assert(rootMoveCount > 0);

            // Cap search time if we have one unfiltered legal move, or if we're in a TB draw at root
            if (rootMoveCount == 1 || m_rootMoves[0].tbWdl == GameResult::kDraw) {
                m_limiter->stopEarly();
            }
        }

        const auto contempt = wdl::unnormalizeScore(g_opts.contempt, pos.classicalMaterial());

        m_contempt[pos.stm().idx()] = contempt;
        m_contempt[pos.nstm().idx()] = -contempt;

        m_setupInfo.rootPos = pos;

        m_setupInfo.keyHistorySize = util::pad<usize{256}>(keyHistory.size());
        m_setupInfo.keyHistory = keyHistory;

        m_startTime = startTime;

        m_stop.store(false, std::memory_order::seq_cst);
        m_runningThreads.store(static_cast<i32>(m_threads.size()));

        m_searching.store(true, std::memory_order::relaxed);

        m_idleBarrier.arriveAndWait();
        m_setupBarrier.arriveAndWait();
    }

    void Searcher::stop() {
        m_stop.store(true, std::memory_order::relaxed);
        waitForStop();
    }

    void Searcher::waitForStop() {
        std::unique_lock lock{m_stopMutex};
        if (m_runningThreads.load() > 0) {
            m_stopSignal.wait(lock, [this] { return m_runningThreads.load(std::memory_order::seq_cst) == 0; });
        }
    }

    ThreadData& Searcher::take(u32 numaId) {
        stopThreads();

        m_resetBarrier.reset(1);
        m_idleBarrier.reset(1);

        m_threads.clear();
        m_threads.shrink_to_fit();

        m_threadData.resize(1);
        m_threadData.shrink_to_fit();

        auto& thread = m_threadData[0];

        thread = std::make_unique<ThreadData>();

        thread->id = 0;

        thread->numaId = numaId;
        thread->nnueState.setNetwork(eval::getNetwork(numaId));
        thread->correctionHistory = m_corrhists.get(numaId);

        return *thread;
    }

    std::pair<Score, Score> Searcher::runDatagenSearch() {
        auto& thread = *m_threadData[0];

        if (!thread.rootMoves.empty()) {
            // ensure a nullmove is returned in mate and stalemate
            thread.pvMove().pv.reset();
        }

        m_rootMoves.clear();
        populateDefaultRootMoves(thread.rootPos);

        if (m_rootMoves.empty()) {
            return {-kScoreMate, -kScoreMate};
        }

        rankTbMoves(thread.rootPos, thread.keyHistory);

        m_multiPv = 1;
        m_infinite = false;

        m_runningThreads.store(1);
        m_stop.store(false, std::memory_order::seq_cst);

        const auto score = searchRoot(thread, false);

        const auto whitePovScore = thread.rootPos.stm() == Colors::kBlack ? -score : score;
        return {whitePovScore, wdl::normalizeScore(whitePovScore, thread.rootPos.classicalMaterial())};
    }

    void Searcher::runBenchSearch(BenchData& data) {
        auto& thread = *m_threadData[0];

        m_rootMoves.clear();
        populateDefaultRootMoves(thread.rootPos);

        if (m_rootMoves.empty()) {
            println("no legal moves");
            return;
        }

        m_infinite = false;
        m_multiPv = 1;
        m_contempt = {};

        thread.nnueState.reset(thread.rootPos);

        m_runningThreads.store(1);
        m_stop.store(false, std::memory_order::seq_cst);

        m_startTime = Instant::now();

        searchRoot(thread, false);

        data.time = m_startTime.elapsed();
        data.nodes = thread.search.loadNodes();
    }

    void Searcher::setThreads(u32 threadCount) {
        if (threadCount == m_threads.size()) {
            return;
        }

        stopThreads();

        m_quit.store(false, std::memory_order::seq_cst);

        m_threads.clear();
        m_threads.shrink_to_fit();
        m_threads.reserve(threadCount);

        m_threadData.clear();
        m_threadData.resize(threadCount);
        m_threadData.shrink_to_fit();

        m_initBarrier.reset(threadCount + 1);

        m_resetBarrier.reset(threadCount + 1);
        m_idleBarrier.reset(threadCount + 1);
        m_setupBarrier.reset(threadCount + 1);

        m_searchEndBarrier.reset(threadCount);

        for (u32 threadId = 0; threadId < threadCount; ++threadId) {
            m_threads.emplace_back([this, threadId] { run(threadId); });
        }

        m_initBarrier.arriveAndWait();
    }

    void Searcher::populateDefaultRootMoves(const Position& pos) {
        ScoredMoveList generated{};
        generateAll(generated, pos);

        for (const auto [move, _s] : generated) {
            m_rootMoves.emplace_back(move);
        }

        m_rootMoveCount = m_rootMoves.size();
    }

    void Searcher::rankTbMoves(const Position& pos, std::span<const u64> keys) {
        if (!g_opts.syzygyEnabled
            || pos.occ().popcount() > std::min(g_opts.syzygyProbeLimit, static_cast<i32>(TB_LARGEST)))
        {
            return;
        }

        const auto [wdl, dtzSucceeded] = tb::probeRoot(pos, keys, m_rootMoves);

        if (wdl != GameResult::kNone) {
            m_tbRoot = true;
        }

        if (dtzSucceeded || wdl != GameResult::kWin) {
            m_probeWdl = false;
        }

        if (g_opts.multiPv > 1) {
            return;
        }

        m_rootMoveCount = 0;

        for (const auto& rootMove : m_rootMoves) {
            if (rootMove.tbRank < m_rootMoves[0].tbRank) {
                break;
            }

            ++m_rootMoveCount;
        }

        if (!m_silent) {
            print("info string Filtered root moves:");

            for (const auto& rootMove : m_rootMoves) {
                if (rootMove.tbRank < m_rootMoves[0].tbRank) {
                    break;
                }

                print(" {}", rootMove.move());
            }

            println();
        }
    }

    void Searcher::stopThreads() {
        m_quit.store(true, std::memory_order::release);

        m_resetBarrier.arriveAndWait();
        m_idleBarrier.arriveAndWait();

        for (auto& thread : m_threads) {
            thread.join();
        }
    }

    void Searcher::run(u32 threadId) {
        numa::bindThread(threadId);

        // Ensure thread data is allocated on the correct
        // NUMA node by initialising it from this thread
        m_threadData[threadId] = std::make_unique<ThreadData>();

        auto& thread = *m_threadData[threadId];

        thread.id = threadId;
        thread.numaId = threadId;

        thread.nnueState.setNetwork(eval::getNetwork(threadId));
        thread.correctionHistory = m_corrhists.get(threadId);

        m_initBarrier.arriveAndWait();

        while (true) {
            m_resetBarrier.arriveAndWait();
            m_idleBarrier.arriveAndWait();

            if (m_quit.load(std::memory_order::acquire)) {
                return;
            }

            searchRoot(thread, true);
        }
    }

    Score Searcher::searchRoot(ThreadData& thread, bool actualSearch) {
        if (actualSearch) {
            thread.search = SearchData{};
            thread.rootPos = m_setupInfo.rootPos;

            thread.keyHistory.clear();
            thread.keyHistory.reserve(m_setupInfo.keyHistorySize);

            std::ranges::copy(m_setupInfo.keyHistory, std::back_inserter(thread.keyHistory));

            thread.nnueState.reset(thread.rootPos);

            m_setupBarrier.arriveAndWait();
        }

        assert(!m_rootMoves.empty());

        thread.rootMoves.clear();
        std::ranges::copy(m_rootMoves, std::back_inserter(thread.rootMoves));

        thread.history.age();

        auto& searchData = thread.search;

        PvList rootPv{};

        searchData.nodes = 0;

        thread.optimism = {};

        thread.depthCompleted = 0;

        for (i32 depth = 1;; ++depth) {
            searchData.rootDepth = depth;

            for (auto& move : thread.rootMoves) {
                move.previousScore = move.score;
            }

            thread.pvStart = 0;
            thread.pvEnd = 0;

            for (thread.pvIdx = 0; thread.pvIdx < m_multiPv; ++thread.pvIdx) {
                if (thread.pvIdx == thread.pvEnd) {
                    // We've reached the end of this block of root moves (or this is the first PV).
                    // Find the end of the next block by scanning to the next root move with a lower TB rank,
                    //  or the end of the list.
                    // When multipv == 1, this has the effect of filtering out all suboptimal root moves from being
                    //  searched.

                    thread.pvStart = thread.pvIdx;

                    const auto& firstRootMove = thread.rootMoves[thread.pvIdx];

                    for (thread.pvEnd = thread.pvIdx + 1; thread.pvEnd < thread.rootMoves.size(); ++thread.pvEnd) {
                        if (thread.rootMoves[thread.pvEnd].tbRank < firstRootMove.tbRank) {
                            break;
                        }
                    }
                }

                searchData.seldepth = 0;

                const auto& rootMove = thread.rootMoves[thread.pvIdx];

                if (depth > 1) {
                    const auto optimism =
                        optimismScale() * rootMove.averageScore / (std::abs(rootMove.averageScore) + optimismStretch());
                    thread.optimism[thread.rootPos.stm().idx()] = optimism;
                    thread.optimism[thread.rootPos.nstm().idx()] = -optimism;
                }

                auto delta = initialAspWindow();

                auto alpha = -kScoreInf;
                auto beta = kScoreInf;

                if (depth >= 3) {
                    // messy but we can overflow here
                    delta += static_cast<i32>(
                        static_cast<i64>(std::abs(rootMove.averageSquaredScore)) * aspSqScoreScale() / 1048576
                    );

                    assert(delta > 0);

                    const auto lastScore = rootMove.windowScore;

                    alpha = std::max(lastScore - delta, -kScoreInf);
                    beta = std::min(lastScore + delta, kScoreInf);
                }

                i32 aspReduction = 0;

                while (!hasStopped()) {
                    // count the root node
                    searchData.incNodes();

                    const auto aspDepth = std::max(depth - aspReduction, 1); // paranoia
                    const auto score =
                        search<true, true>(thread, thread.rootPos, rootPv, aspDepth, 0, 0, alpha, beta, false);

                    thread.sortRemainingRootMoves();

                    if (thread.datagen && isDecisive(score)) {
                        m_stop.store(true, std::memory_order::relaxed);
                    }

                    if ((score > alpha && score < beta) || hasStopped()) {
                        break;
                    }

                    if (thread.isMainThread() && !m_silent && !g_opts.minimal && g_opts.multiPv == 1) {
                        const auto time = elapsed();
                        if (time >= kWidenReportDelay) {
                            reportSingle(thread, thread.pvIdx, time);
                        }
                    }

                    if (score <= alpha) {
                        aspReduction = 0;

                        beta = (alpha + beta) / 2;
                        alpha = std::max(score - delta, -kScoreInf);
                    } else {
                        aspReduction = std::min(aspReduction + 1, 3);
                        beta = std::min(score + delta, kScoreInf);
                    }

                    delta += delta * aspWideningFactor() / 16;
                }

                thread.sortSearchedRootMoves();

                assert(thread.pvMove().pv.length > 0);

                if (thread.isMainThread()) {
                    const bool lastPv = thread.pvIdx + 1 == m_multiPv;

                    if (lastPv && !hasStopped()) {
                        const auto nodes = searchData.loadNodes();
                        m_limiter->update(depth, nodes, thread.pvMove());
                        if (depth >= m_maxDepth || m_limiter->stopSoft(nodes)) {
                            m_stop.store(true, std::memory_order::relaxed);
                        }
                    }

                    if (!m_silent
                        && (hasStopped() || (!g_opts.minimal && (lastPv || elapsed() >= kMultipvVerboseDelay))))
                    {
                        report(thread, elapsed());
                    }
                } else if (depth >= kMaxDepth) {
                    break;
                }

                if (hasStopped()) {
                    break;
                }
            }

            if (hasStopped()) {
                break;
            }

            thread.depthCompleted = depth;
        }

        const auto waitForThreads = [&] {
            {
                const std::unique_lock lock{m_stopMutex};
                --m_runningThreads;
                m_stopSignal.notify_all();
            }

            m_searchEndBarrier.arriveAndWait();
        };

        if (thread.isMainThread()) {
            if (m_infinite) {
                // don't print bestmove until stopped when go infinite'ing
                while (!hasStopped()) {
                    std::this_thread::yield();
                }
            }

            const std::unique_lock lock{m_searchMutex};

            m_stop.store(true, std::memory_order::seq_cst);
            waitForThreads();

            finalReport();

            m_ttable.age();
            stats::print();

            m_searching.store(false, std::memory_order::relaxed);
        } else {
            waitForThreads();
        }

        return thread.pvMove().score;
    }

    template <bool kPvNode, bool kRootNode>
    Score Searcher::search(
        ThreadData& thread,
        const Position& pos,
        PvList& pv,
        i32 depth,
        i32 ply,
        u32 moveStackIdx,
        Score alpha,
        Score beta,
        bool cutnode
    ) {
        assert(ply >= 0 && ply <= kMaxDepth);
        assert(kRootNode || ply > 0);
        assert(kPvNode || alpha + 1 == beta);
        assert(alpha < beta);

        if (!kRootNode && thread.isMainThread() && thread.search.rootDepth > 1) {
            if (m_limiter->stopHard(thread.search.loadNodes())) {
                m_stop.store(true, std::memory_order::relaxed);
                return 0;
            }
        }

        const auto draw = drawScore(thread.search.loadNodes());

        if constexpr (!kRootNode) {
            alpha = std::max(alpha, -kScoreMate + ply);
            beta = std::min(beta, kScoreMate - ply - 1);

            if (alpha >= beta) {
                return alpha;
            }

            if (alpha < draw && pos.hasUpcomingRepetition(ply, thread.keyHistory)) {
                alpha = draw;
                if (alpha >= beta) {
                    return alpha;
                }
            }
        }

        if (depth <= 0) {
            return qsearch<kPvNode>(thread, pos, pv, ply, moveStackIdx, alpha, beta);
        }

        if constexpr (kPvNode) {
            thread.search.updateSeldepth(ply);
        }

        if (depth > kMaxDepth) {
            depth = kMaxDepth;
        }

        const bool inCheck = pos.isCheck();

        if (ply > kMaxDepth) {
            return inCheck ? 0
                           : eval::adjustedStaticEval(
                                 pos,
                                 thread.optimism,
                                 thread.keyHistory,
                                 thread.nnueState,
                                 thread.correctionHistory,
                                 m_contempt
                             );
        }

        assert(!kPvNode || !cutnode);

        const auto* parent = kRootNode ? nullptr : &thread.stack[ply - 1];
        auto& curr = thread.stack[ply];

        assert(!kRootNode || curr.excluded == kNullMove);

        auto& moveStack = thread.moveStack[moveStackIdx];

        ProbedTTableEntry ttEntry{};
        bool ttHit = false;

        if (!curr.excluded) {
            ttHit = m_ttable.probe(ttEntry, pos.key(), ply, pos.halfmove());

            if (!kPvNode && ttEntry.depth >= depth && (ttEntry.score <= alpha || cutnode)
                && (ttEntry.flag == TtFlag::kExact                                     //
                    || (ttEntry.flag == TtFlag::kUpperBound && ttEntry.score <= alpha) //
                    || (ttEntry.flag == TtFlag::kLowerBound && ttEntry.score >= beta)))
            {
                if (ttEntry.score >= beta && ttEntry.move && !pos.isNoisy(ttEntry.move) && pos.isLegal(ttEntry.move)) {
                    const auto bonus =
                        historyBonus(depth, ttCutoffBonusDepthScale(), ttCutoffBonusOffset(), maxTtCutoffBonus());
                    thread.history.updateQuietScore(
                        thread.conthist,
                        ply,
                        pos.threats(),
                        pos.pieceOn(ttEntry.move.fromSq()),
                        pos.king(pos.nstm()),
                        ttEntry.move,
                        bonus
                    );
                }

                if (pos.halfmove() < 90) {
                    return ttEntry.score;
                }
            }

            curr.ttpv = kPvNode || ttEntry.wasPv;
        }

        const auto ttMove =
            (kRootNode && thread.search.rootDepth > 1) ? thread.rootMoves[thread.pvIdx].pv.moves[0] : ttEntry.move;

        curr.ttMove = ttMove;
        curr.moveCount = 0;

        const bool ttMoveNoisy = ttMove && pos.isNoisy(ttMove);

        const auto pieceCount = pos.occ().popcount();

        auto syzygyMin = -kScoreMate;
        auto syzygyMax = kScoreMate;

        const auto syzygyPieceLimit = std::min(g_opts.syzygyProbeLimit, static_cast<i32>(TB_LARGEST));

        // Probe the Syzygy tablebases for a WDL result
        // if there are few enough pieces left on the board
        if (!kRootNode && !curr.excluded && g_opts.syzygyEnabled && m_probeWdl && pieceCount <= syzygyPieceLimit
            && (pieceCount < syzygyPieceLimit || depth >= g_opts.syzygyProbeDepth) && pos.halfmove() == 0
            && pos.castlingRooks() == CastlingRooks{})
        {
            const auto result = tb::probeWdl(pos);

            if (result != GameResult::kNone) {
                thread.search.incTbHits();

                Score score;
                TtFlag flag;

                if (result == GameResult::kWin) {
                    score = kScoreTbWin - ply;
                    flag = TtFlag::kLowerBound;
                } else if (result == GameResult::kLoss) {
                    score = -kScoreTbWin + ply;
                    flag = TtFlag::kUpperBound;
                } else {
                    score = draw;
                    flag = TtFlag::kExact;
                }

                if (flag == TtFlag::kExact                             //
                    || (flag == TtFlag::kUpperBound && score <= alpha) //
                    || (flag == TtFlag::kLowerBound && score >= beta))
                {
                    m_ttable.put(pos.key(), score, kScoreNone, kNullMove, depth, ply, flag, curr.ttpv);
                    return score;
                }

                if constexpr (kPvNode) {
                    if (flag == TtFlag::kUpperBound) {
                        syzygyMax = score;
                    } else { // lower bound (win)
                        if (score > alpha) {
                            alpha = score;
                        }
                        syzygyMin = score;
                    }
                }
            }
        }

        if (depth >= 3 && !curr.excluded && (kPvNode || cutnode) && (!ttMove || ttEntry.depth + 3 < depth)) {
            --depth;
        }

        Score rawStaticEval{};
        std::optional<Score> complexity{};

        if (!curr.excluded) {
            if (inCheck) {
                rawStaticEval = kScoreNone;
            } else if (ttHit && ttEntry.staticEval != kScoreNone) {
                rawStaticEval = ttEntry.staticEval;
            } else {
                rawStaticEval = eval::staticEval(pos, thread.nnueState, m_contempt);
            }

            if (!ttHit) {
                m_ttable.putStaticEval(pos.key(), rawStaticEval, curr.ttpv);
            }

            if (inCheck) {
                curr.staticEval = kScoreNone;
            } else {
                Score corrDelta{};
                curr.staticEval = eval::adjustEval(
                    pos,
                    thread.optimism,
                    thread.keyHistory,
                    thread.correctionHistory,
                    rawStaticEval,
                    &corrDelta
                );
                complexity = corrDelta;
            }

            if (!kRootNode && !inCheck && parent->move && parent->quiet && parent->staticEval != kScoreNone) {
                const auto parentGain = -parent->staticEval - curr.staticEval;
                const auto bonus =
                    std::clamp(parentGain * evalPolicyScale(), evalPolicyMin(), evalPolicyMax()) + evalPolicyOffset();
                thread.history
                    .updateMainHistory(parent->threats, parent->moving, parent->oppKingSq, parent->move, bonus);
            }
        }

        const bool improving = [&] {
            if (inCheck) {
                return false;
            }
            if (ply > 1 && thread.stack[ply - 2].staticEval != kScoreNone) {
                return curr.staticEval > thread.stack[ply - 2].staticEval;
            }
            if (ply > 3 && thread.stack[ply - 4].staticEval != kScoreNone) {
                return curr.staticEval > thread.stack[ply - 4].staticEval;
            }
            return true;
        }();

        if (!kPvNode && !inCheck && !curr.excluded) {
            if (depth < kMaxDepth && parent->reduction >= 3 && parent->staticEval != kScoreNone
                && curr.staticEval + parent->staticEval <= 0)
            {
                ++depth;
            }

            if (depth >= 2 && parent->reduction >= 2 && parent->staticEval != kScoreNone
                && curr.staticEval + parent->staticEval >= hindsightReductionMargin())
            {
                --depth;
            }

            const auto rfpMargin = [&] {
                i32 margin = 0;
                margin += rfpLinearMargin() * depth;
                margin += rfpQuadMargin() * depth * depth;
                margin -= rfpImprovingMargin() * improving;
                if (complexity) {
                    margin += *complexity * rfpCorrplexityScale() / 262144;
                }
                return margin;
            };

            if (depth <= 12 && curr.staticEval - rfpMargin() >= beta) {
                return !isDecisive(curr.staticEval) && !isDecisive(beta)
                         ? util::ilerp<1024>(curr.staticEval, beta, rfpFailFirmT())
                         : curr.staticEval;
            }

            if (depth <= 4 && std::abs(alpha) < 2000 && (!ttMove || ttMoveNoisy)
                && curr.staticEval + razoringMargin() * depth <= alpha)
            {
                const auto score = qsearch(thread, pos, pv, ply, moveStackIdx, alpha, alpha + 1);
                if (score <= alpha) {
                    return score;
                }
            }

            const auto nmpBetaMargin = [&] {
                auto margin = nmpBetaBaseMargin();
                margin -= depth * nmpBetaMarginDepthScale() / 128;
                margin -= improving * nmpBetaImprovingMargin();
                return std::max(margin, 0);
            };

            if (depth >= 4 && ply >= thread.minNmpPly && curr.staticEval >= beta + nmpBetaMargin()
                && !parent->move.isNull() && !(ttEntry.flag == TtFlag::kUpperBound && ttEntry.score < beta)
                && !pos.bbs().nonPk(pos.stm()).empty())
            {
                m_ttable.prefetch(pos.key() ^ keys::color());

                const auto R = 6 + depth / 5;

                const auto score = [&] {
                    const auto [newPos, guard] = thread.applyNullmove(pos, ply);
                    return -search(
                        thread,
                        newPos,
                        curr.pv,
                        depth - R,
                        ply + 1,
                        moveStackIdx,
                        -beta,
                        -beta + 1,
                        !cutnode
                    );
                }();

                if (hasStopped()) {
                    return 0;
                }

                if (score >= beta) {
                    if (depth <= 14 || thread.minNmpPly > 0) {
                        return isWin(score) ? beta : score;
                    }

                    thread.minNmpPly = ply + (depth - R) * 3 / 4;

                    const auto verifScore =
                        search(thread, pos, pv, depth - R, ply, moveStackIdx + 1, beta - 1, beta, true);

                    thread.minNmpPly = 0;

                    if (hasStopped()) {
                        return 0;
                    }

                    if (verifScore >= beta) {
                        return verifScore;
                    }
                } else if (depth >= 2 && score >= beta - nmpNearMissThreshold()) {
                    --depth;
                }
            }

            const auto probcutBeta = beta + probcutMargin() - improving * probcutImprovingMargin();
            const auto probcutDepth = std::max(depth - 3, 1);

            if (!curr.ttpv && depth >= 7 && !isDecisive(beta) && (!ttMove || ttMoveNoisy)
                && !(ttHit && ttEntry.depth >= probcutDepth && ttEntry.score < probcutBeta))
            {
                const auto seeThreshold = (probcutBeta - curr.staticEval) * probcutSeeScale() / 16;

                auto generator = MoveGenerator::probcut(pos, ttMove, moveStack.movegenData, thread.history);

                while (const auto move = generator.next()) {
                    if (!see::see(pos, move, seeThreshold)) {
                        continue;
                    }

                    thread.search.incNodes();

                    m_ttable.prefetch(pos.roughKeyAfter(move));

                    const auto [newPos, guard] = thread.applyMove(pos, ply, move);

                    auto score =
                        -qsearch(thread, newPos, curr.pv, ply + 1, moveStackIdx + 1, -probcutBeta, -probcutBeta + 1);

                    if (score >= probcutBeta) {
                        score = -search(
                            thread,
                            newPos,
                            curr.pv,
                            probcutDepth - 1,
                            ply + 1,
                            moveStackIdx + 1,
                            -probcutBeta,
                            -probcutBeta + 1,
                            !cutnode
                        );
                    }

                    if (hasStopped()) {
                        return 0;
                    }

                    if (score >= probcutBeta) {
                        m_ttable
                            .put(pos.key(), score, rawStaticEval, move, probcutDepth, ply, TtFlag::kLowerBound, false);
                        return score;
                    }
                }
            }
        }

        moveStack.failLowQuiets.clear();
        moveStack.failLowNoisies.clear();

        auto bestMove = kNullMove;
        auto bestScore = -kScoreInf;

        auto ttFlag = TtFlag::kUpperBound;

        auto generator = MoveGenerator::main(pos, moveStack.movegenData, ttMove, thread.history, thread.conthist, ply);

        i32 legalMoves = 0;
        i32 alphaRaises = 0;

        while (const auto move = generator.next()) {
            if (move == curr.excluded) {
                continue;
            }

            if constexpr (kRootNode) {
                if (!thread.isLegalRootMove(move)) {
                    continue;
                }

                assert(pos.isLegal(move));
            }

            const bool quietOrLosing = generator.stage() > MovegenStage::kGoodNoisy;

            const bool noisy = pos.isNoisy(move);
            const auto moving = pos.pieceOn(move.fromSq());

            const auto captured = pos.captureTarget(move);

            const auto baseLmr = g_lmrTable[noisy][depth][legalMoves + 1];

            const auto history = [&] {
                if (noisy) {
                    return thread.history.getNoisy(move, captured, pos.threats());
                } else {
                    i32 history = 0;

                    history += thread.history.getButterfly(pos.stm(), pos.threats(), move) * searchButterflyWeight();
                    history += thread.history.getPieceTo(pos.threats(), moving, move) * searchPieceToWeight();

                    history += getConthist(thread.conthist, ply, moving, move, 1) * searchCont1Weight();
                    history += getConthist(thread.conthist, ply, moving, move, 2) * searchCont2Weight();
                    history += getConthist(thread.conthist, ply, moving, move, 4) * searchCont4Weight();
                    history += getConthist(thread.conthist, ply, moving, move, 6) * searchCont6Weight();

                    return history / 1024;
                }
            }();

            if ((!kRootNode || thread.search.rootDepth == 1) && !isLoss(bestScore) && (!kPvNode || !thread.datagen)) {
                const auto lmrDepth = [&] {
                    auto r = baseLmr;
                    r += curr.ttpv * lmrDepthTtpvScale();
                    return std::max(depth - r / 1024, 0);
                }();

                if (!noisy) {
                    if (legalMoves >= kLmpTable[improving][std::min(depth, 15)] + history * lmpHistoryScale() / 8388608)
                    {
                        generator.skipQuiets();
                        continue;
                    }

                    if (lmrDepth <= 5 && history < quietHistPruningMargin() * depth + quietHistPruningOffset()) {
                        generator.skipQuiets();
                        continue;
                    }

                    if (!inCheck && lmrDepth <= 8 && std::abs(alpha) < 2000 && !pos.givesDirectCheck(move)
                        && curr.staticEval + fpMargin() + depth * fpScale() + history / fpHistoryDivisor() <= alpha)
                    {
                        generator.skipQuiets();
                        continue;
                    }
                } else if (depth <= 4 && history < noisyHistPruningMargin() * depth * depth + noisyHistPruningOffset())
                {
                    continue;
                }

                const auto seeThreshold =
                    noisy
                        ? std::min(seePruningThresholdNoisy() * depth - history / seePruningNoisyHistDivisor(), 0)
                        : std::min(
                              seePruningThresholdQuiet() * lmrDepth * lmrDepth - history / seePruningQuietHistDivisor(),
                              0
                          );

                if (quietOrLosing && !see::see(pos, move, seeThreshold)) {
                    continue;
                }
            }

            if constexpr (kPvNode) {
                curr.pv.length = 0;
            }

            const auto prevNodes = thread.search.loadNodes();

            thread.search.incNodes();
            curr.moveCount = ++legalMoves;

            if (kRootNode && g_opts.showCurrMove && !m_silent && !g_opts.minimal && thread.isMainThread()
                && elapsed() > kCurrmoveReportDelay)
            {
                const auto moveNumber = thread.pvIdx + legalMoves;
                println("info depth {} currmove {} currmovenumber {}", depth, move, moveNumber);
            }

            i32 extension{};

            if (!kRootNode && move == ttMove && !curr.excluded) {
                if (depth >= 6 + curr.ttpv && ttEntry.depth >= depth - 5 && ttEntry.flag != TtFlag::kUpperBound
                    && !isDecisive(ttEntry.score))
                {
                    const auto sBetaMargin = sBetaBaseMargin() + sBetaPrevPvMargin() * (curr.ttpv && !kPvNode);
                    const auto sBeta = ttEntry.score - depth * sBetaMargin / 128;

                    const auto sDepth = (depth - 1) / 2;

                    curr.excluded = move;

                    const auto score =
                        search(thread, pos, pv, sDepth, ply, moveStackIdx + 1, sBeta - 1, sBeta, cutnode);

                    curr.excluded = kNullMove;

                    if (score < sBeta) {
                        const auto corr = complexity.value_or(0);
                        const auto doubleCorr =
                            static_cast<i32>(static_cast<i64>(corr) * doubleExtCorrScale() / 16777216);
                        const auto tripleCorr =
                            static_cast<i32>(static_cast<i64>(corr) * tripleExtCorrScale() / 16777216);
                        const auto doubleMargin = doubleExtBaseMargin()                                //
                                                + kPvNode * doubleExtPvMargin()                        //
                                                + (kPvNode && !ttEntry.wasPv) * doubleExtNewPvMargin() //
                                                - doubleCorr;
                        const auto tripleMargin = tripleExtBaseMargin()                                //
                                                + kPvNode * tripleExtPvMargin()                        //
                                                + (kPvNode && !ttEntry.wasPv) * tripleExtNewPvMargin() //
                                                + ttMoveNoisy * tripleExtNoisyMargin()                 //
                                                - tripleCorr;
                        extension = 1 + (score < sBeta - doubleMargin) + (score < sBeta - tripleMargin);
                    } else if (!kPvNode && score >= beta) {
                        return !isDecisive(score) ? util::ilerp<1024>(score, beta, multicutFailFirmT()) : score;
                    } else if (ttEntry.score >= beta) {
                        extension = -3;
                    } else if (cutnode) {
                        extension = -2;
                    }
                } else if (
                    depth <= 7 && !inCheck && curr.staticEval <= alpha - ldseMargin()
                    && ttEntry.flag == TtFlag::kLowerBound
                )
                {
                    extension = 1
                              + (!kPvNode && !thread.datagen && !ttMoveNoisy && ttEntry.depth >= depth - 3
                                 && curr.staticEval <= alpha - ldseDoubleExtMargin());
                }
            }

            cutnode |= extension < 0;

            m_ttable.prefetch(pos.roughKeyAfter(move));

            const auto [newPos, guard] = thread.applyMove(pos, ply, move);

            const bool givesCheck = newPos.isCheck();

            Score score{};

            if (newPos.isDrawn(ply, thread.keyHistory)) {
                score = draw;
            } else {
                auto newDepth = depth + extension - 1;

                const auto lmrHistory = [&] {
                    if (noisy) {
                        return history;
                    } else {
                        i32 history = 0;

                        history += thread.history.getButterfly(pos.stm(), pos.threats(), move) * lmrButterflyWeight();
                        history += thread.history.getPieceTo(pos.threats(), moving, move) * lmrPieceToWeight();

                        history += getConthist(thread.conthist, ply, moving, move, 1) * lmrCont1Weight();
                        history += getConthist(thread.conthist, ply, moving, move, 2) * lmrCont2Weight();
                        history += getConthist(thread.conthist, ply, moving, move, 4) * lmrCont4Weight();
                        history += getConthist(thread.conthist, ply, moving, move, 6) * lmrCont6Weight();

                        return history / 1024;
                    }
                }();

                auto r = baseLmr + lmrOffset();

                r -= (move == ttMove) * lmrTtMoveReductionScale();
                r += !kPvNode * lmrNonPvReductionScale();
                r -= curr.ttpv * lmrTtpvReductionScale();
                r -= lmrHistory * (noisy ? lmrNoisyHistoryScale() : lmrQuietHistoryScale()) / 4096;
                r -= improving * lmrImprovingReductionScale();
                r -= givesCheck * lmrCheckReductionScale();
                r += cutnode * lmrCutnodeReductionScale();
                r += (curr.ttpv && ttHit && ttEntry.score <= alpha) * lmrTtpvFailLowReductionScale();
                r += alphaRaises * lmrAlphaRaiseReductionScale();
                r += ttMoveNoisy * lmrTtMoveNoisyReductionScale();
                r -= complexity.value_or(0) * lmrComplexityScale() / 262144;
                r -= legalMoves * lmrMoveCountReductionScale();

                if (depth >= 2 && legalMoves >= 2 + kRootNode) {
                    // can't use std::clamp because newDepth can be <0
                    const auto reduced = std::min(std::max(newDepth - r / 1024, 1), newDepth) + kPvNode
                                       + (curr.ttpv && r < lmrTtpvExtThreshold());

                    curr.reduction = newDepth - reduced;
                    score =
                        -search(thread, newPos, curr.pv, reduced, ply + 1, moveStackIdx + 1, -alpha - 1, -alpha, true);
                    curr.reduction = 0;

                    if (score > alpha) {
                        const bool doDeeperSearch =
                            reduced < newDepth && score > bestScore + lmrDeeperBase() + lmrDeeperScale() * newDepth;
                        const bool doShallowerSearch = score < bestScore + newDepth;

                        newDepth += doDeeperSearch - doShallowerSearch;

                        if (reduced < newDepth) {
                            score = -search(
                                thread,
                                newPos,
                                curr.pv,
                                newDepth,
                                ply + 1,
                                moveStackIdx + 1,
                                -alpha - 1,
                                -alpha,
                                !cutnode
                            );
                        }

                        if (!noisy && (score <= alpha || score >= beta) && !hasStopped()) {
                            const auto bonus = score <= alpha ? -historyBonus(
                                                                    newDepth,
                                                                    postLmrContPenaltyDepthScale(),
                                                                    postLmrContPenaltyOffset(),
                                                                    maxPostLmrContPenalty()
                                                                )
                                                              : historyBonus(
                                                                    newDepth,
                                                                    postLmrContBonusDepthScale(),
                                                                    postLmrContBonusOffset(),
                                                                    maxPostLmrContBonus()
                                                                );
                            thread.history.updateConthist(thread.conthist, ply, pos.threats(), moving, move, bonus);
                        }
                    }
                }
                // if we're skipping LMR for some reason (first move in a non-PV
                // node, or the conditions above for LMR were not met) then do an
                // unreduced zero-window search to check if this move can raise alpha
                else if (!kPvNode || legalMoves > 1)
                {
                    const auto reduced = std::min(std::max(newDepth - (r > fdsReductionThreshold()), 1), newDepth);
                    score = -search(
                        thread,
                        newPos,
                        curr.pv,
                        reduced,
                        ply + 1,
                        moveStackIdx + 1,
                        -alpha - 1,
                        -alpha,
                        !cutnode
                    );
                }

                // if we're in a PV node and
                //   - we're searching the first legal move, or
                //   - alpha was raised by a previous zero-window search,
                // then do a full-window search to get the true score of this node
                if (kPvNode && (legalMoves == 1 || score > alpha)) {
                    if (newDepth <= 0 && move == ttMove) {
                        newDepth = 1;
                    }
                    score = -search<
                        true>(thread, newPos, curr.pv, newDepth, ply + 1, moveStackIdx + 1, -beta, -alpha, false);
                }
            }

            if (hasStopped()) {
                return 0;
            }

            if constexpr (kRootNode) {
                auto& rootMove = thread.findRootMove(move);

                rootMove.windowScore = score;
                rootMove.nodes += thread.search.loadNodes() - prevNodes;

                if (legalMoves == 1 || score > alpha) {
                    rootMove.searchedDepth = thread.search.rootDepth;
                    rootMove.seldepth = thread.search.seldepth;

                    rootMove.score = score;
                    rootMove.displayScore = score;

                    rootMove.upperbound = false;
                    rootMove.lowerbound = false;

                    if (score <= alpha) {
                        rootMove.displayScore = alpha;
                        rootMove.upperbound = true;
                    } else if (score >= beta) {
                        rootMove.displayScore = beta;
                        rootMove.lowerbound = true;
                    } else {
                        if (rootMove.averageScore == -kScoreInf) {
                            rootMove.averageScore = score;
                        } else {
                            rootMove.averageScore = (rootMove.averageScore + score) / 2;
                        }

                        if (rootMove.averageSquaredScore == -kScoreInf) {
                            rootMove.averageSquaredScore = score;
                        } else {
                            rootMove.averageSquaredScore = (rootMove.averageSquaredScore + score * std::abs(score)) / 2;
                        }
                    }

                    rootMove.pv.update(move, curr.pv);
                } else {
                    rootMove.score = -kScoreInf;
                }
            }

            if (score > bestScore) {
                bestScore = score;
            }

            if (score > alpha) {
                alpha = score;
                bestMove = move;

                ++alphaRaises;

                if constexpr (kPvNode) {
                    assert(curr.pv.length + 1 <= kMaxDepth);
                    pv.update(move, curr.pv);
                }

                ttFlag = TtFlag::kExact;
            }

            if (score >= beta) {
                ttFlag = TtFlag::kLowerBound;
                break;
            }

            if (move != bestMove) {
                if (noisy) {
                    moveStack.failLowNoisies.tryPush(move);
                } else {
                    moveStack.failLowQuiets.tryPush(move);
                }
            }
        }

        if (legalMoves == 0) {
            if (curr.excluded) {
                return alpha;
            }
            return inCheck ? (-kScoreMate + ply) : 0;
        }

        if (bestMove) {
            const auto historyDepth = depth + (!inCheck && curr.staticEval <= bestScore);

            const auto bonusScale = static_cast<i32>(moveStack.failLowNoisies.size() + moveStack.failLowQuiets.size());
            const auto scaleBonus = [&](i32 bonus) { return kPvNode ? bonus : bonus * (256 + bonusScale) / 256; };

            if (!pos.isNoisy(bestMove)) {
                const auto quietBonus =
                    scaleBonus(historyBonus(historyDepth, quietBonusDepthScale(), quietBonusOffset(), maxQuietBonus()));

                thread.history.updateQuietScore(
                    thread.conthist,
                    ply,
                    pos.threats(),
                    pos.pieceOn(bestMove.fromSq()),
                    pos.king(pos.nstm()),
                    bestMove,
                    quietBonus
                );

                const auto quietPenalty =
                    -historyBonus(historyDepth, quietPenaltyDepthScale(), quietPenaltyOffset(), maxQuietPenalty());

                for (const auto prevQuiet : moveStack.failLowQuiets) {
                    thread.history.updateQuietScore(
                        thread.conthist,
                        ply,
                        pos.threats(),
                        pos.pieceOn(prevQuiet.fromSq()),
                        pos.king(pos.nstm()),
                        prevQuiet,
                        quietPenalty
                    );
                }

                const auto noisyPenalty = -historyBonus(
                    historyDepth,
                    quietBmNoisyPenaltyDepthScale(),
                    quietBmNoisyPenaltyOffset(),
                    maxQuietBmNoisyPenalty()
                );

                for (const auto prevNoisy : moveStack.failLowNoisies) {
                    const auto captured = pos.captureTarget(prevNoisy);
                    thread.history.updateNoisyScore(prevNoisy, captured, pos.threats(), noisyPenalty);
                }
            } else {
                const auto captured = pos.captureTarget(bestMove);
                const auto noisyBonus =
                    scaleBonus(historyBonus(historyDepth, noisyBonusDepthScale(), noisyBonusOffset(), maxNoisyBonus()));
                thread.history.updateNoisyScore(bestMove, captured, pos.threats(), noisyBonus);

                const auto noisyPenalty = -historyBonus(
                    historyDepth,
                    noisyBmNoisyPenaltyDepthScale(),
                    noisyBmNoisyPenaltyOffset(),
                    maxNoisyBmNoisyPenalty()
                );

                for (const auto prevNoisy : moveStack.failLowNoisies) {
                    const auto prevCaptured = pos.captureTarget(prevNoisy);
                    thread.history.updateNoisyScore(prevNoisy, prevCaptured, pos.threats(), noisyPenalty);
                }
            }
        } else if (!kRootNode && parent->move) {
            if (parent->quiet) {
                const auto bonus = historyBonus(depth, pcmBonusDepthScale(), pcmBonusOffset(), maxPcmBonus());

                auto weight = pcmBaseWeight();

                weight += std::min(depth * pcmDepthWeight(), pcmDepthMax());
                weight += (parent->moveCount >= 8) * pcmParentMoveCountWeight();
                weight += (parent->move == parent->ttMove) * pcmParentTtMoveWeight();
                weight += (!inCheck && bestScore < curr.staticEval - pcmStaticEvalThreshold()) * pcmStaticEvalWeight();
                weight += (parent->staticEval != kScoreNone
                           && bestScore < -parent->staticEval - pcmParentStaticEvalThreshold())
                        * pcmParentStaticEvalWeight();

                weight = std::max(weight, 0);

                const auto scaled = bonus * weight / 1024;

                thread.history.updateMainHistory(
                    parent->threats,
                    parent->moving,
                    parent->oppKingSq,
                    parent->move,
                    scaled * pcmMainUpdateWeight() / 1024
                );
            } else {
                thread.history.updateNoisyScore(parent->move, parent->captured, parent->threats, noisyPcmBonus());
            }
        }

        if (bestScore >= beta && !isDecisive(bestScore) && !isDecisive(beta)) {
            bestScore = (bestScore * depth + beta) / (depth + 1);
        }

        bestScore = std::clamp(bestScore, syzygyMin, syzygyMax);

        if (!curr.excluded) {
            if (!inCheck && (bestMove.isNull() || !pos.isNoisy(bestMove))
                && (ttFlag == TtFlag::kExact                                          //
                    || (ttFlag == TtFlag::kUpperBound && bestScore < curr.staticEval) //
                    || (ttFlag == TtFlag::kLowerBound && bestScore > curr.staticEval)))
            {
                thread.correctionHistory->update(pos, thread.keyHistory, depth, bestScore, curr.staticEval);
            }

            if (!kRootNode || thread.pvIdx == 0) {
                m_ttable.put(pos.key(), bestScore, rawStaticEval, bestMove, depth, ply, ttFlag, curr.ttpv);
            }
        }

        return bestScore;
    }

    template <bool kPvNode>
    Score Searcher::qsearch(
        ThreadData& thread,
        const Position& pos,
        PvList& pv,
        i32 ply,
        u32 moveStackIdx,
        Score alpha,
        Score beta
    ) {
        assert(ply > 0 && ply <= kMaxDepth);

        if (thread.isMainThread() && thread.search.rootDepth > 1) {
            if (m_limiter->stopHard(thread.search.loadNodes())) {
                m_stop.store(true, std::memory_order::relaxed);
                return 0;
            }
        }

        const auto draw = drawScore(thread.search.loadNodes());

        if (alpha < draw && pos.hasUpcomingRepetition(ply, thread.keyHistory)) {
            alpha = draw;
            if (alpha >= beta) {
                return alpha;
            }
        }

        const bool inCheck = pos.isCheck();

        if constexpr (kPvNode) {
            thread.search.updateSeldepth(ply);
        }

        if (ply > kMaxDepth) {
            return inCheck ? 0
                           : eval::adjustedStaticEval(
                                 pos,
                                 thread.optimism,
                                 thread.keyHistory,
                                 thread.nnueState,
                                 thread.correctionHistory,
                                 m_contempt
                             );
        }

        auto& curr = thread.stack[ply];

        ProbedTTableEntry ttEntry{};
        const bool ttHit = m_ttable.probe(ttEntry, pos.key(), ply, pos.halfmove());

        if (!kPvNode
            && (ttEntry.flag == TtFlag::kExact                                     //
                || (ttEntry.flag == TtFlag::kUpperBound && ttEntry.score <= alpha) //
                || (ttEntry.flag == TtFlag::kLowerBound && ttEntry.score >= beta)))
        {
            return ttEntry.score;
        }

        curr.ttpv = kPvNode || ttEntry.wasPv;

        Score rawStaticEval, eval;

        if (inCheck) {
            rawStaticEval = kScoreNone;
            eval = -kScoreMate + ply;
        } else {
            if (ttHit && ttEntry.staticEval != kScoreNone) {
                rawStaticEval = ttEntry.staticEval;
            } else {
                rawStaticEval = eval::staticEval(pos, thread.nnueState, m_contempt);
            }

            if (!ttHit) {
                m_ttable.putStaticEval(pos.key(), rawStaticEval, curr.ttpv);
            }

            const auto staticEval =
                eval::adjustEval(pos, thread.optimism, thread.keyHistory, thread.correctionHistory, rawStaticEval);

            if (ttEntry.flag == TtFlag::kExact                                         //
                || (ttEntry.flag == TtFlag::kUpperBound && ttEntry.score < staticEval) //
                || (ttEntry.flag == TtFlag::kLowerBound && ttEntry.score > staticEval))
            {
                eval = ttEntry.score;
            } else {
                eval = staticEval;
            }

            if (eval >= beta) {
                return !isDecisive(eval) && !isDecisive(beta) ? util::ilerp<1024>(eval, beta, standPatFailFirmT())
                                                              : eval;
            }

            if (eval > alpha) {
                alpha = eval;
            }
        }

        const auto futility = eval + qsearchFpMargin();

        auto bestMove = kNullMove;
        auto bestScore = eval;

        auto ttFlag = TtFlag::kUpperBound;

        const bool searchQuiets =
            !kPvNode && ttEntry.move && ttEntry.flag != TtFlag::kUpperBound && !pos.isNoisy(ttEntry.move);
        auto generator = MoveGenerator::qsearch(
            pos,
            thread.moveStack[moveStackIdx].movegenData,
            ttEntry.move,
            thread.history,
            thread.conthist,
            ply,
            searchQuiets
        );

        u32 legalMoves = 0;

        while (const auto move = generator.next()) {
            if (!isLoss(bestScore)) {
                if (!inCheck && futility <= alpha && !see::see(pos, move, 1)) {
                    if (bestScore < futility) {
                        bestScore = futility;
                    }
                    continue;
                }

                if (legalMoves >= 2) {
                    break;
                }

                if (!see::see(pos, move, qsearchSeeThreshold())) {
                    continue;
                }
            }

            if constexpr (kPvNode) {
                curr.pv.length = 0;
            }

            ++legalMoves;

            thread.search.incNodes();

            m_ttable.prefetch(pos.roughKeyAfter(move));

            const auto [newPos, guard] = thread.applyMove(pos, ply, move);

            const auto score = newPos.isDrawn(ply, thread.keyHistory)
                                 ? draw
                                 : -qsearch<kPvNode>(thread, newPos, curr.pv, ply + 1, moveStackIdx + 1, -beta, -alpha);

            if (hasStopped()) {
                return 0;
            }

            if (!isLoss(score)) {
                generator.skipQuiets();
            }

            if (score > bestScore) {
                bestScore = score;
            }

            if (score > alpha) {
                alpha = score;
                bestMove = move;

                if constexpr (kPvNode) {
                    assert(curr.pv.length + 1 <= kMaxDepth);
                    pv.update(move, curr.pv);
                }

                ttFlag = TtFlag::kExact;
            }

            if (score >= beta) {
                ttFlag = TtFlag::kLowerBound;
                break;
            }
        }

        // stalemate not handled
        if (inCheck && legalMoves == 0) {
            return -kScoreMate + ply;
        }

        m_ttable.put(pos.key(), bestScore, rawStaticEval, bestMove, 0, ply, ttFlag, curr.ttpv);

        return bestScore;
    }

    void Searcher::reportSingle(const ThreadData& thread, u32 pvIdx, f64 time) {
        if (m_silent) {
            return;
        }

        const auto& move = thread.rootMoves[pvIdx];

        bool upperbound = move.upperbound;
        bool lowerbound = move.lowerbound;

        auto score = move.displayScore;

        if (move.score == -kScoreInf) {
            score = move.previousScore;

            // previous scores must be exact, as the depth was completed
            upperbound = false;
            lowerbound = false;
        }

        assert(std::abs(score) < kScoreMate);

        usize nodes = 0;

        for (const auto& worker : m_threadData) {
            nodes += worker->search.loadNodes();
        }

        const auto ms = static_cast<usize>(time * 1000.0);
        const auto nps = static_cast<usize>(static_cast<f64>(nodes) / time);

        print("info ");

        if (g_opts.multiPv > 1) {
            print("multipv {} ", pvIdx + 1);
        }

        print("depth {} seldepth {} time {} nodes {} nps {} score ", move.searchedDepth, move.seldepth, ms, nodes, nps);

        if (!move.tbRange.contains(score)) {
            score = move.tbRange.clamp(score);

            upperbound = false;
            lowerbound = false;
        } else if (std::abs(score) <= 2) { // draw score
            score = 0;
        }

        const auto material = thread.rootPos.classicalMaterial();

        // mates
        if (std::abs(score) > kScoreTbWin) {
            if (score > 0) {
                print("mate {}", (kScoreMate - score + 1) / 2);
            } else {
                print("mate {}", -(kScoreMate + score) / 2);
            }
        } else {
            // adjust score to 100cp == 50% win probability
            const auto normScore = wdl::normalizeScore(score, material);
            print("cp {}", normScore);
        }

        if (upperbound) {
            print(" upperbound");
        }

        if (lowerbound) {
            print(" lowerbound");
        }

        // wdl display
        if (g_opts.showWdl) {
            if (isWin(score)) {
                print(" wdl 1000 0 0");
            } else if (isLoss(score)) {
                print(" wdl 0 0 1000");
            } else {
                const auto [wdlWin, wdlLoss] = wdl::wdlModel(score, material);
                const auto wdlDraw = 1000 - wdlWin - wdlLoss;

                print(" wdl {} {} {}", wdlWin, wdlDraw, wdlLoss);
            }
        }

        print(" hashfull {}", m_ttable.full());

        if (g_opts.syzygyEnabled) {
            usize tbhits = 0;

            if (m_tbRoot) {
                ++tbhits;
            }

            for (const auto& worker : m_threadData) {
                tbhits += worker->search.loadTbHits();
            }

            print(" tbhits {}", tbhits);
        }

        print(" pv");

        for (u32 i = 0; i < move.pv.length; ++i) {
            print(" {}", move.pv.moves[i]);
        }

        println();
    }

    void Searcher::report(const ThreadData& thread, f64 time) {
        if (m_silent) {
            return;
        }

        for (u32 pvIdx = 0; pvIdx < m_multiPv; ++pvIdx) {
            reportSingle(thread, pvIdx, time);
        }
    }

    const ThreadData& Searcher::selectThread() const {
        if (m_threadData.size() == 1) {
            return *m_threadData[0];
        }

        const auto skipThread = [&](const ThreadData& thread) {
            // if we received `go depth N`, avoid printing depth >N
            return thread.pvMove().score == -kScoreInf || thread.pvMove().searchedDepth > m_maxDepth;
        };

        // Thread selection logic ported from SF

        auto lowestRootScore = kScoreInf;

        for (const auto& thread : m_threadData) {
            if (skipThread(*thread)) {
                continue;
            }
            const auto score = thread->pvMove().score;
            if (score < lowestRootScore) {
                lowestRootScore = score;
            }
        }

        const auto threadWeight = [&](const ThreadData& thread) {
            assert(thread.pvMove().score != -kScoreInf);
            return (thread.pvMove().score - lowestRootScore + threadWeightScoreOffset()) * thread.depthCompleted;
        };

        std::unordered_map<u16, i32> moveVotes{};

        const auto bestMoveVotes = [&](const ThreadData& thread) -> i32& {
            return moveVotes[thread.pvMove().move().data()];
        };

        for (const auto& thread : m_threadData) {
            if (skipThread(*thread)) {
                continue;
            }
            bestMoveVotes(*thread) += threadWeight(*thread);
        }

        const auto* bestThread = m_threadData[0].get();

        auto bestRootScore = bestThread->pvMove().score;
        auto bestVotes = bestMoveVotes(*bestThread);

        const auto acceptCandidateThread = [&](const ThreadData* thread) {
            bestThread = thread;
            bestRootScore = thread->pvMove().score;
            bestVotes = bestMoveVotes(*thread);
        };

        for (usize threadIdx = 1; threadIdx < m_threadData.size(); ++threadIdx) {
            const auto* thread = m_threadData[threadIdx].get();

            if (skipThread(*thread)) {
                continue;
            }

            const auto rootScore = thread->pvMove().score;

            assert(rootScore != -kScoreInf);

            if (bestRootScore == -kScoreInf) {
                acceptCandidateThread(thread);
                continue;
            }

            // if the best thread has a proven win, only take a better win
            if (isWin(bestRootScore)) {
                if (rootScore > bestRootScore) {
                    acceptCandidateThread(thread);
                }
                continue;
            }

            // if the best thread has a proven loss, take the candidate if it has a shorter one
            if (isLoss(bestRootScore)) {
                if (isLoss(rootScore) && rootScore < bestRootScore) {
                    acceptCandidateThread(thread);
                }
                continue;
            }

            // if the best thread has any proven decisive score, take it
            if (isDecisive(rootScore)) {
                acceptCandidateThread(thread);
                continue;
            }

            const auto votes = bestMoveVotes(*thread);

            // take the move with the most votes
            if (votes > bestVotes) {
                acceptCandidateThread(thread);
                continue;
            }

            // given moves with equal votes, take the highest weighted thread,
            //   but avoid truncated PVs from failhighs/lows
            if (votes == bestVotes
                && (threadWeight(*thread) * (thread->pvMove().pv.length > 2))
                       > (threadWeight(*bestThread) * (bestThread->pvMove().pv.length > 2)))
            {
                acceptCandidateThread(thread);
                continue;
            }
        }

        assert(!skipThread(*bestThread));

        if (!g_opts.minimal) {
            println("info string Selected thread {}", bestThread->id);
        }

        return *bestThread;
    }

    void Searcher::finalReport() {
        if (m_silent) {
            return;
        }

        const auto& bestThread = selectThread();

        // the main thread already printed its info before stopping
        if (!bestThread.isMainThread()) {
            report(bestThread, elapsed());
        }

        println("bestmove {}", bestThread.pvMove().move());
    }
} // namespace stormphrax::search
