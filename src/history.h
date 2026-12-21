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

#pragma once

#include "types.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <span>
#include <utility>

#include "bitboard.h"
#include "move.h"
#include "tunable.h"
#include "util/multi_array.h"

namespace stormphrax {
    using HistoryScore = i16;

    struct HistoryEntry {
        i16 value{};

        HistoryEntry() = default;
        HistoryEntry(HistoryScore v) :
                value{v} {}

        [[nodiscard]] inline operator HistoryScore() const {
            return value;
        }

        inline HistoryEntry& operator=(HistoryScore v) {
            value = v;
            return *this;
        }

        inline void update(HistoryScore bonus, i32 max) {
            value += bonus - value * std::abs(bonus) / max;
        }

        inline void updateWithBase(HistoryScore bonus, i32 base, i32 max) {
            value += bonus - base * std::abs(bonus) / max;
        }
    };

    [[nodiscard]] inline HistoryScore historyBonus(i32 depth, i32 depthScale, i32 offset, i32 max) {
        return static_cast<HistoryScore>(std::clamp(depth * depthScale - offset, 0, max));
    }

    class ContinuationSubtable {
    public:
        //TODO take two args when c++23 is usable
        inline HistoryScore operator[](std::pair<Piece, Move> move) const {
            const auto [piece, mv] = move;
            return m_data[piece.idx()][mv.toSq().idx()];
        }

        inline HistoryEntry& operator[](std::pair<Piece, Move> move) {
            const auto [piece, mv] = move;
            return m_data[piece.idx()][mv.toSq().idx()];
        }

    private:
        // [piece type][to]
        util::MultiArray<HistoryEntry, Pieces::kCount, Squares::kCount> m_data{};
    };

    [[nodiscard]] inline HistoryScore getConthist(
        std::span<ContinuationSubtable* const> continuations,
        i32 ply,
        Piece moving,
        Move move,
        i32 offset
    ) {
        if (offset <= ply) {
            return (*continuations[ply - offset])[{moving, move}];
        }

        return 0;
    }

    class HistoryTables {
    public:
        inline void clear() {
            std::memset(&m_butterfly, 0, sizeof(m_butterfly));
            std::memset(&m_pieceTo, 0, sizeof(m_pieceTo));
            std::memset(&m_kingRelative, 0, sizeof(m_kingRelative));
            std::memset(&m_continuation, 0, sizeof(m_continuation));
            std::memset(&m_noisy, 0, sizeof(m_noisy));
        }

        inline void age() {
            using namespace tunable;

            for (i32 stm = 0; stm < Colors::kCount; ++stm) {
                for (i32 from = 0; from < Squares::kCount; ++from) {
                    for (i32 to = 0; to < Squares::kCount; ++to) {
                        for (i32 srcThreat = 0; srcThreat < 2; ++srcThreat) {
                            for (i32 dstThreat = 0; dstThreat < 2; ++dstThreat) {
                                auto& v = m_butterfly[stm][from][to][srcThreat][dstThreat];
                                v = v * butterflyAgeingWeight() / 1024;
                            }
                        }
                    }
                }
            }

            for (i32 piece = 0; piece < Pieces::kCount; ++piece) {
                for (i32 to = 0; to < Squares::kCount; ++to) {
                    for (i32 srcThreat = 0; srcThreat < 2; ++srcThreat) {
                        for (i32 dstThreat = 0; dstThreat < 2; ++dstThreat) {
                            auto& v = m_pieceTo[piece][to][srcThreat][dstThreat];
                            v = v * pieceToAgeingWeight() / 1024;
                        }
                    }
                }
            }
        }

        [[nodiscard]] inline const ContinuationSubtable& contTable(Piece moving, Square to) const {
            return m_continuation[moving.idx()][to.idx()];
        }

        [[nodiscard]] inline ContinuationSubtable& contTable(Piece moving, Square to) {
            return m_continuation[moving.idx()][to.idx()];
        }

        inline void updateMainHistory(Bitboard threats, Piece moving, Square oppKingSq, Move move, HistoryScore bonus) {
            using namespace tunable;
            butterflyEntry(moving.color(), threats, move)
                .update(bonus * butterflyUpdateWeight() / 1024, maxButterflyHistory());
            pieceToEntry(threats, moving, move).update(bonus * pieceToUpdateWeight() / 1024, maxPieceToHistory());
            kingRelativeEntry(threats, moving, oppKingSq, move).update(bonus, 16384);
        }

        inline void updateConthist(
            std::span<ContinuationSubtable*> continuations,
            i32 ply,
            Bitboard threats,
            Piece moving,
            Move move,
            HistoryScore bonus
        ) {
            using namespace tunable;

            i32 base = 0;

            base += getButterfly(moving.color(), threats, move) * contBaseButterflyWeight();
            base += getPieceTo(threats, moving, move) * contBasePieceToWeight();

            base += getConthist(continuations, ply, moving, move, 1) * contBaseCont1Weight();
            base += getConthist(continuations, ply, moving, move, 2) * contBaseCont2Weight();
            base += getConthist(continuations, ply, moving, move, 4) * contBaseCont4Weight();
            base += getConthist(continuations, ply, moving, move, 6) * contBaseCont6Weight();

            base /= 1024;

            updateConthist(continuations, ply, moving, move, base, bonus * cont1UpdateWeight() / 1024, 1);
            updateConthist(continuations, ply, moving, move, base, bonus * cont2UpdateWeight() / 1024, 2);
            updateConthist(continuations, ply, moving, move, base, bonus * cont4UpdateWeight() / 1024, 4);
            updateConthist(continuations, ply, moving, move, base, bonus * cont6UpdateWeight() / 1024, 6);
        }

        inline void updateQuietScore(
            std::span<ContinuationSubtable*> continuations,
            i32 ply,
            Bitboard threats,
            Piece moving,
            Square oppKingSq,
            Move move,
            HistoryScore bonus
        ) {
            updateMainHistory(threats, moving, oppKingSq, move, bonus);
            updateConthist(continuations, ply, threats, moving, move, bonus);
        }

        inline void updateNoisyScore(Move move, Piece captured, Bitboard threats, HistoryScore bonus) {
            noisyEntry(move, captured, threats.hasSq(move.toSq())).update(bonus, tunable::maxNoisyHistory());
        }

        [[nodiscard]] inline i32 getButterfly(Color stm, Bitboard threats, Move move) const {
            return butterflyEntry(stm, threats, move);
        }

        [[nodiscard]] inline i32 getPieceTo(Bitboard threats, Piece moving, Move move) const {
            return pieceToEntry(threats, moving, move);
        }

        [[nodiscard]] inline i32 getKingRelative(Bitboard threats, Piece moving, Square oppKingSq, Move move) const {
            return kingRelativeEntry(threats, moving, oppKingSq, move);
        }

        [[nodiscard]] inline i32 getNoisy(Move move, Piece captured, Bitboard threats) const {
            return noisyEntry(move, captured, threats.hasSq(move.toSq()));
        }

    private:
        // [stm][from][to][from attacked][to attacked]
        util::MultiArray<HistoryEntry, Colors::kCount, Squares::kCount, Squares::kCount, 2, 2> m_butterfly{};
        // [piece][to]
        util::MultiArray<HistoryEntry, Pieces::kCount, Squares::kCount, 2, 2> m_pieceTo{};
        // [piece][to k-r file][to k-r rank][from attacked][to attacked]
        util::MultiArray<HistoryEntry, Pieces::kCount, 15, 15, 2, 2> m_kingRelative{};
        // [prev piece][to][curr piece type][to]
        util::MultiArray<ContinuationSubtable, Pieces::kCount, Squares::kCount> m_continuation{};

        // [from][to][captured][defended]
        // additional slot for non-capture queen promos
        util::MultiArray<HistoryEntry, Squares::kCount, Squares::kCount, Pieces::kCount + 1, 2> m_noisy{};

        static inline void updateConthist(
            std::span<ContinuationSubtable*> continuations,
            i32 ply,
            Piece moving,
            Move move,
            i32 base,
            HistoryScore bonus,
            i32 offset
        ) {
            if (offset <= ply) {
                (*continuations[ply - offset])[{moving, move}].updateWithBase(bonus, base, tunable::maxConthist());
            }
        }

        [[nodiscard]] inline const HistoryEntry& butterflyEntry(Color stm, Bitboard threats, Move move) const {
            return m_butterfly[stm.idx()][move.fromSqIdx()][move.toSqIdx()][threats.hasSq(move.fromSq())]
                              [threats.hasSq(move.toSq())];
        }

        [[nodiscard]] inline HistoryEntry& butterflyEntry(Color stm, Bitboard threats, Move move) {
            return m_butterfly[stm.idx()][move.fromSqIdx()][move.toSqIdx()][threats.hasSq(move.fromSq())]
                              [threats.hasSq(move.toSq())];
        }

        [[nodiscard]] inline const HistoryEntry& pieceToEntry(Bitboard threats, Piece moving, Move move) const {
            return m_pieceTo[moving.idx()][move.toSqIdx()][threats.hasSq(move.fromSq())][threats.hasSq(move.toSq())];
        }

        [[nodiscard]] inline HistoryEntry& pieceToEntry(Bitboard threats, Piece moving, Move move) {
            return m_pieceTo[moving.idx()][move.toSqIdx()][threats.hasSq(move.fromSq())][threats.hasSq(move.toSq())];
        }

        [[nodiscard]] inline const HistoryEntry& kingRelativeEntry(
            Bitboard threats,
            Piece moving,
            Square oppKingSq,
            Move move
        ) const {
            const auto [file, rank] = kingRelativeFileRank(move.toSq(), oppKingSq);
            return m_kingRelative[moving.idx()][file][rank][threats.hasSq(move.fromSq())][threats.hasSq(move.toSq())];
        }

        [[nodiscard]] inline HistoryEntry& kingRelativeEntry(
            Bitboard threats,
            Piece moving,
            Square oppKingSq,
            Move move
        ) {
            const auto [file, rank] = kingRelativeFileRank(move.toSq(), oppKingSq);
            return m_kingRelative[moving.idx()][file][rank][threats.hasSq(move.fromSq())][threats.hasSq(move.toSq())];
        }

        [[nodiscard]] inline const HistoryEntry& noisyEntry(Move move, Piece captured, bool defended) const {
            return m_noisy[move.fromSqIdx()][move.toSqIdx()][captured.idx()][defended];
        }

        [[nodiscard]] inline HistoryEntry& noisyEntry(Move move, Piece captured, bool defended) {
            return m_noisy[move.fromSqIdx()][move.toSqIdx()][captured.idx()][defended];
        }

        [[nodiscard]] static inline std::pair<usize, usize> kingRelativeFileRank(Square sq, Square oppKingSq) {
            const usize file = sq.file() - oppKingSq.file() + 7;
            const usize rank = sq.rank() - oppKingSq.rank() + 7;
            return {file, rank};
        }
    };
} // namespace stormphrax
