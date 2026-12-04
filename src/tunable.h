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

#include <array>

#include "core.h"
#include "util/multi_array.h"

#ifndef SP_EXTERNAL_TUNE
    #define SP_EXTERNAL_TUNE 0
#endif

#if SP_EXTERNAL_TUNE
    #include <functional>
    #include <string>
    #include <string_view>

    #include "util/range.h"
#endif

namespace stormphrax::tunable {
    void init();

    // [noisy][depth][legal moves]
    extern util::MultiArray<i32, 2, 256, 256> g_lmrTable;

    // [coloured piece], +1 for none
    extern std::array<i32, 13> g_seeValues;
    extern std::array<PieceType, PieceTypes::kCount> g_seeOrderedPts;

    void updateQuietLmrTable();
    void updateNoisyLmrTable();

    void updateSeeTables();

#define SP_TUNABLE_ASSERTS(Default, Min, Max, Step) \
    static_assert((Default) >= (Min)); \
    static_assert((Default) <= (Max)); \
    static_assert((Min) < (Max)); \
    static_assert((Min) + (Step) <= (Max)); \
    static_assert((Step) >= 0.5);

#define SP_TUNABLE_ASSERTS_F64(Default, Min, Max, Step, Q) \
    SP_TUNABLE_ASSERTS( \
        static_cast<i32>((Default) * (Q)), \
        static_cast<i32>((Min) * (Q)), \
        static_cast<i32>((Max) * (Q)), \
        static_cast<i32>((Step) * (Q)) \
    ) \
    static_assert((Q) > 0); \
    static_assert(static_cast<f64>(static_cast<i32>(Q)) == (Q));

#if SP_EXTERNAL_TUNE
    struct TunableParam {
        std::string name;
        std::string lowerName;
        i32 defaultValue;
        i32 value;
        util::Range<i32> range;
        f64 step;
        std::function<void()> callback;
    };

    TunableParam& addTunableParam(
        std::string_view name,
        i32 value,
        i32 min,
        i32 max,
        f64 step,
        std::function<void()> callback
    );

    #define SP_TUNABLE_PARAM(Name, Default, Min, Max, Step) \
        SP_TUNABLE_ASSERTS(Default, Min, Max, Step) \
        inline TunableParam& param_##Name = addTunableParam(#Name, Default, Min, Max, Step, nullptr); \
        [[nodiscard]] inline i32 Name() { \
            return param_##Name.value; \
        }

    #define SP_TUNABLE_PARAM_CALLBACK(Name, Default, Min, Max, Step, Callback) \
        SP_TUNABLE_ASSERTS(Default, Min, Max, Step) \
        inline TunableParam& param_##Name = addTunableParam(#Name, Default, Min, Max, Step, Callback); \
        [[nodiscard]] inline i32 Name() { \
            return param_##Name.value; \
        }

    //TODO tune these as actual floating-point values
    #define SP_TUNABLE_PARAM_F64(Name, Default, Min, Max, Step, Q) \
        SP_TUNABLE_ASSERTS_F64(Default, Min, Max, Step, Q) \
        inline TunableParam& param_##Name = \
            addTunableParam(#Name, (Default) * (Q), (Min) * (Q), (Max) * (Q), (Step) * (Q), nullptr); \
        [[nodiscard]] inline f64 Name() { \
            return static_cast<f64>(param_##Name.value) / (Q); \
        }
#else
    #define SP_TUNABLE_PARAM(Name, Default, Min, Max, Step) \
        SP_TUNABLE_ASSERTS(Default, Min, Max, Step) \
        [[nodiscard]] constexpr i32 Name() { \
            return Default; \
        }
    #define SP_TUNABLE_PARAM_CALLBACK(Name, Default, Min, Max, Step, Callback) \
        SP_TUNABLE_PARAM(Name, Default, Min, Max, Step)

    #define SP_TUNABLE_PARAM_F64(Name, Default, Min, Max, Step, Q) \
        SP_TUNABLE_ASSERTS_F64(Default, Min, Max, Step, Q) \
        [[nodiscard]] constexpr f64 Name() { \
            return Default; \
        }
#endif

    SP_TUNABLE_PARAM(defaultMovesToGo, 19, 12, 40, 1)
    SP_TUNABLE_PARAM_F64(incrementScale, 0.94, 0.5, 1.5, 0.05, 100)
    SP_TUNABLE_PARAM_F64(softTimeScale, 0.68, 0.5, 1.0, 0.05, 100)
    SP_TUNABLE_PARAM_F64(hardTimeScale, 0.65, 0.2, 1.0, 0.05, 100)

    SP_TUNABLE_PARAM_F64(nodeTmBase, 2.59, 1.5, 3.0, 0.1, 100)
    SP_TUNABLE_PARAM_F64(nodeTmScale, 1.6, 1.0, 2.5, 0.1, 100)
    SP_TUNABLE_PARAM_F64(nodeTmScaleMin, 0.188, 0.001, 1.0, 0.1, 1000)

    SP_TUNABLE_PARAM_F64(bmStabilityTmMin, 0.78, 0.4, 1.0, 0.03, 100)
    SP_TUNABLE_PARAM_F64(bmStabilityTmMax, 2.36, 1.2, 10.0, 0.4, 100)
    SP_TUNABLE_PARAM_F64(bmStabilityTmScale, 8.59, 2.0, 15.0, 0.65, 100)
    SP_TUNABLE_PARAM_F64(bmStabilityTmOffset, 0.9, 0.5, 2.0, 0.08, 100)
    SP_TUNABLE_PARAM_F64(bmStabilityTmPower, -2.57, -4.0, -1.5, 0.13, 100)

    SP_TUNABLE_PARAM_F64(scoreTrendTmMin, 0.63, 0.4, 1.0, 0.03, 100)
    SP_TUNABLE_PARAM_F64(scoreTrendTmMax, 2.48, 1.2, 10.0, 0.4, 100)
    SP_TUNABLE_PARAM_F64(scoreTrendTmScoreScale, 4.94, 0.1, 10.0, 0.5, 100)
    SP_TUNABLE_PARAM_F64(scoreTrendTmStretch, 0.94, 0.1, 2.0, 0.1, 100)
    SP_TUNABLE_PARAM_F64(scoreTrendTmScale, 0.36, 0.1, 0.9, 0.04, 100)
    SP_TUNABLE_PARAM_F64(scoreTrendTmPositiveScale, 0.94, 0.5, 2.0, 0.075, 100)
    SP_TUNABLE_PARAM_F64(scoreTrendTmNegativeScale, 1.1, 0.5, 2.0, 0.075, 100)

    SP_TUNABLE_PARAM_F64(timeScaleMin, 0.09, 0.001, 1.0, 0.1, 1000)

    SP_TUNABLE_PARAM_CALLBACK(seeValuePawn, 96, 50, 200, 7.5, updateSeeTables)
    SP_TUNABLE_PARAM_CALLBACK(seeValueKnight, 436, 300, 700, 25, updateSeeTables)
    SP_TUNABLE_PARAM_CALLBACK(seeValueBishop, 461, 300, 700, 25, updateSeeTables)
    SP_TUNABLE_PARAM_CALLBACK(seeValueRook, 634, 400, 1000, 30, updateSeeTables)
    SP_TUNABLE_PARAM_CALLBACK(seeValueQueen, 1268, 800, 1600, 40, updateSeeTables)

    SP_TUNABLE_PARAM(pawnCorrhistWeight, 187, 32, 384, 18)
    SP_TUNABLE_PARAM(nonPawnCorrhistWeight, 152, 32, 384, 18)
    SP_TUNABLE_PARAM(majorCorrhistWeight, 120, 32, 384, 18)

    SP_TUNABLE_PARAM(contCorrhist1Weight, 167, 32, 384, 18)
    SP_TUNABLE_PARAM(contCorrhist2Weight, 208, 32, 384, 18)

    SP_TUNABLE_PARAM(initialAspWindow, 9, 1, 50, 2)
    SP_TUNABLE_PARAM(aspSqScoreScale, 65, 0, 1024, 30)
    SP_TUNABLE_PARAM(aspWideningFactor, 19, 1, 24, 2)

    SP_TUNABLE_PARAM(goodNoisySeeOffset, 88, -384, 384, 40)

    SP_TUNABLE_PARAM(movepickButterflyWeight, 532, 0, 4096, 100)
    SP_TUNABLE_PARAM(movepickPieceToWeight, 482, 0, 4096, 100)
    SP_TUNABLE_PARAM(movepickCont1Weight, 1026, 0, 4096, 100)
    SP_TUNABLE_PARAM(movepickCont2Weight, 1072, 0, 4096, 100)
    SP_TUNABLE_PARAM(movepickCont4Weight, 655, 0, 4096, 100)
    SP_TUNABLE_PARAM(movepickCont6Weight, 292, 0, 4096, 100)

    SP_TUNABLE_PARAM(directCheckBonus, 10191, 2048, 16384, 716)
    SP_TUNABLE_PARAM(directCheckSeeThreshold, -38, -300, 100, 60)

    SP_TUNABLE_PARAM(maxTtCutoffBonus, 3068, 1024, 4096, 256)
    SP_TUNABLE_PARAM(ttCutoffBonusDepthScale, 287, 128, 512, 32)
    SP_TUNABLE_PARAM(ttCutoffBonusOffset, 407, 0, 768, 64)

    SP_TUNABLE_PARAM(evalPolicyScale, 10, 5, 20, 0.7)
    SP_TUNABLE_PARAM(evalPolicyMin, -1989, -4000, -1000, 150)
    SP_TUNABLE_PARAM(evalPolicyMax, 1721, 1000, 4000, 150)
    SP_TUNABLE_PARAM(evalPolicyOffset, 548, 0, 1200, 60)

    SP_TUNABLE_PARAM(hindsightReductionMargin, 202, 100, 400, 15)

    SP_TUNABLE_PARAM(rfpLinearMargin, 92, 25, 150, 5)
    SP_TUNABLE_PARAM(rfpQuadMargin, 6, 0, 25, 1.2)
    SP_TUNABLE_PARAM(rfpImprovingMargin, 76, 25, 150, 5)
    SP_TUNABLE_PARAM(rfpCorrplexityScale, 66, 16, 128, 5)
    SP_TUNABLE_PARAM(rfpFailFirmT, 726, 0, 1024, 51)

    SP_TUNABLE_PARAM(razoringMargin, 350, 100, 700, 40)

    SP_TUNABLE_PARAM(nmpBetaBaseMargin, 174, 100, 400, 30)
    SP_TUNABLE_PARAM(nmpBetaMarginDepthScale, 1350, 128, 2560, 60)
    SP_TUNABLE_PARAM(nmpBetaImprovingMargin, 41, 10, 80, 6)

    SP_TUNABLE_PARAM(probcutMargin, 319, 150, 400, 40)
    SP_TUNABLE_PARAM(probcutImprovingMargin, 40, -250, 250, 40)
    SP_TUNABLE_PARAM(probcutSeeScale, 16, 6, 24, 3)

    SP_TUNABLE_PARAM(searchButterflyWeight, 592, 0, 4096, 100)
    SP_TUNABLE_PARAM(searchPieceToWeight, 372, 0, 4096, 100)
    SP_TUNABLE_PARAM(searchCont1Weight, 1002, 0, 4096, 100)
    SP_TUNABLE_PARAM(searchCont2Weight, 1128, 0, 4096, 100)
    SP_TUNABLE_PARAM(searchCont4Weight, 681, 0, 4096, 100)
    SP_TUNABLE_PARAM(searchCont6Weight, 343, 0, 4096, 100)

    SP_TUNABLE_PARAM(lmrDepthTtpvScale, 708, 384, 1536, 64)

    SP_TUNABLE_PARAM(lmpHistoryScale, 922, 384, 3072, 100)

    SP_TUNABLE_PARAM(fpMargin, 265, 120, 400, 20)
    SP_TUNABLE_PARAM(fpScale, 68, 30, 120, 4)
    SP_TUNABLE_PARAM(fpHistoryDivisor, 99, 32, 384, 18)

    SP_TUNABLE_PARAM(quietHistPruningMargin, -2080, -4000, -1000, 175)
    SP_TUNABLE_PARAM(quietHistPruningOffset, -1331, -4000, 4000, 400)

    SP_TUNABLE_PARAM(noisyHistPruningMargin, -1186, -4000, -1000, 175)
    SP_TUNABLE_PARAM(noisyHistPruningOffset, -1019, -4000, 4000, 400)

    SP_TUNABLE_PARAM(seePruningThresholdQuiet, -21, -80, -1, 12)
    SP_TUNABLE_PARAM(seePruningThresholdNoisy, -113, -120, -40, 20)

    SP_TUNABLE_PARAM(seePruningNoisyHistDivisor, 73, 12, 256, 10)

    SP_TUNABLE_PARAM(sBetaBaseMargin, 140, 32, 256, 12)
    SP_TUNABLE_PARAM(sBetaPrevPvMargin, 128, 32, 256, 12)

    SP_TUNABLE_PARAM(doubleExtBaseMargin, 11, -20, 50, 4)
    SP_TUNABLE_PARAM(doubleExtPvMargin, 128, 75, 300, 12)
    SP_TUNABLE_PARAM(doubleExtCorrScale, 825, 0, 8192, 128)
    SP_TUNABLE_PARAM(doubleExtNewPvMargin, 44, 0, 100, 5)

    SP_TUNABLE_PARAM(tripleExtBaseMargin, 104, 30, 150, 8)
    SP_TUNABLE_PARAM(tripleExtPvMargin, 376, 200, 800, 30)
    SP_TUNABLE_PARAM(tripleExtNoisyMargin, 201, 100, 400, 15)
    SP_TUNABLE_PARAM(tripleExtCorrScale, 1050, 0, 8192, 128)
    SP_TUNABLE_PARAM(tripleExtNewPvMargin, 46, 0, 100, 5)

    SP_TUNABLE_PARAM(multicutFailFirmT, 566, 0, 1024, 51)

    SP_TUNABLE_PARAM(ldseMargin, 22, 10, 60, 3)

    SP_TUNABLE_PARAM_CALLBACK(quietLmrBase, 81, 50, 120, 10, updateQuietLmrTable)
    SP_TUNABLE_PARAM_CALLBACK(quietLmrDivisor, 202, 100, 300, 20, updateQuietLmrTable)

    SP_TUNABLE_PARAM_CALLBACK(noisyLmrBase, -10, -50, 75, 10, updateNoisyLmrTable)
    SP_TUNABLE_PARAM_CALLBACK(noisyLmrDivisor, 245, 150, 350, 20, updateNoisyLmrTable)

    SP_TUNABLE_PARAM(lmrButterflyWeight, 459, 0, 4096, 100)
    SP_TUNABLE_PARAM(lmrPieceToWeight, 404, 0, 4096, 100)
    SP_TUNABLE_PARAM(lmrCont1Weight, 1165, 0, 4096, 100)
    SP_TUNABLE_PARAM(lmrCont2Weight, 1296, 0, 4096, 100)
    SP_TUNABLE_PARAM(lmrCont4Weight, 440, 0, 4096, 100)
    SP_TUNABLE_PARAM(lmrCont6Weight, 258, 0, 4096, 100)

    SP_TUNABLE_PARAM(lmrOffset, -88, -2048, 2048, 50)
    SP_TUNABLE_PARAM(lmrNonPvReductionScale, 1019, 256, 3072, 96)
    SP_TUNABLE_PARAM(lmrTtpvReductionScale, 1168, 256, 3072, 96)
    SP_TUNABLE_PARAM(lmrImprovingReductionScale, 1209, 256, 3072, 96)
    SP_TUNABLE_PARAM(lmrCheckReductionScale, 780, 256, 3072, 96)
    SP_TUNABLE_PARAM(lmrCutnodeReductionScale, 2043, 256, 3072, 96)
    SP_TUNABLE_PARAM(lmrTtpvFailLowReductionScale, 1033, 256, 3072, 96)
    SP_TUNABLE_PARAM(lmrAlphaRaiseReductionScale, 522, 256, 3072, 96)
    SP_TUNABLE_PARAM(lmrTtMoveNoisyReductionScale, 1007, 256, 3072, 96)
    SP_TUNABLE_PARAM(lmrMoveCountReductionScale, 43, 0, 128, 10)

    SP_TUNABLE_PARAM(lmrQuietHistoryScale, 435, 192, 768, 28)
    SP_TUNABLE_PARAM(lmrNoisyHistoryScale, 403, 192, 768, 28)

    SP_TUNABLE_PARAM(lmrComplexityScale, 481, 256, 1024, 38)

    SP_TUNABLE_PARAM(lmrTtpvExtThreshold, -695, -3072, 0, 152)

    SP_TUNABLE_PARAM(lmrDeeperBase, 40, 20, 100, 6)
    SP_TUNABLE_PARAM(lmrDeeperScale, 4, 3, 12, 1)

    SP_TUNABLE_PARAM(maxPostLmrContBonus, 2778, 1024, 4096, 256)
    SP_TUNABLE_PARAM(postLmrContBonusDepthScale, 284, 128, 512, 32)
    SP_TUNABLE_PARAM(postLmrContBonusOffset, 527, 0, 768, 64)

    SP_TUNABLE_PARAM(maxPostLmrContPenalty, 1084, 1024, 4096, 256)
    SP_TUNABLE_PARAM(postLmrContPenaltyDepthScale, 314, 128, 512, 32)
    SP_TUNABLE_PARAM(postLmrContPenaltyOffset, 386, 0, 768, 64)

    SP_TUNABLE_PARAM(maxButterflyHistory, 16381, 8192, 32768, 256)
    SP_TUNABLE_PARAM(maxPieceToHistory, 16187, 8192, 32768, 256)
    SP_TUNABLE_PARAM(maxConthist, 16420, 8192, 32768, 256)
    SP_TUNABLE_PARAM(maxNoisyHistory, 16388, 8192, 32768, 256)

    SP_TUNABLE_PARAM(maxQuietBonus, 2900, 1024, 4096, 256)
    SP_TUNABLE_PARAM(quietBonusDepthScale, 312, 128, 512, 32)
    SP_TUNABLE_PARAM(quietBonusOffset, 298, 0, 768, 64)

    SP_TUNABLE_PARAM(maxQuietPenalty, 1346, 1024, 4096, 256)
    SP_TUNABLE_PARAM(quietPenaltyDepthScale, 388, 128, 512, 32)
    SP_TUNABLE_PARAM(quietPenaltyOffset, 182, 0, 768, 64)

    SP_TUNABLE_PARAM(maxNoisyBonus, 2655, 1024, 4096, 256)
    SP_TUNABLE_PARAM(noisyBonusDepthScale, 288, 128, 512, 32)
    SP_TUNABLE_PARAM(noisyBonusOffset, 512, 0, 768, 64)

    SP_TUNABLE_PARAM(maxNoisyBmNoisyPenalty, 1932, 1024, 4096, 256)
    SP_TUNABLE_PARAM(noisyBmNoisyPenaltyDepthScale, 288, 128, 512, 32)
    SP_TUNABLE_PARAM(noisyBmNoisyPenaltyOffset, 182, 0, 768, 64)

    SP_TUNABLE_PARAM(maxQuietBmNoisyPenalty, 1534, 1024, 4096, 256)
    SP_TUNABLE_PARAM(quietBmNoisyPenaltyDepthScale, 413, 128, 512, 32)
    SP_TUNABLE_PARAM(quietBmNoisyPenaltyOffset, 135, 0, 768, 64)

    SP_TUNABLE_PARAM(maxPcmBonus, 1254, 768, 4096, 256)
    SP_TUNABLE_PARAM(pcmBonusDepthScale, 141, 64, 512, 32)
    SP_TUNABLE_PARAM(pcmBonusOffset, 91, 0, 768, 64)

    SP_TUNABLE_PARAM(pcmBaseWeight, 231, -1024, 1024, 51)
    SP_TUNABLE_PARAM(pcmDepthWeight, 387, 0, 768, 38)
    SP_TUNABLE_PARAM(pcmParentMoveCountWeight, 1031, 0, 2048, 100)
    SP_TUNABLE_PARAM(pcmParentTtMoveWeight, 927, 0, 2048, 100)
    SP_TUNABLE_PARAM(pcmStaticEvalWeight, 1000, 0, 2048, 100)
    SP_TUNABLE_PARAM(pcmParentStaticEvalWeight, 1024, 0, 2048, 100)

    SP_TUNABLE_PARAM(pcmDepthMax, 3920, 2048, 8192, 300)

    SP_TUNABLE_PARAM(pcmStaticEvalThreshold, 105, 40, 240, 20)
    SP_TUNABLE_PARAM(pcmParentStaticEvalThreshold, 145, 40, 240, 20)

    SP_TUNABLE_PARAM(pcmMainUpdateWeight, 913, 512, 2048, 76)

    SP_TUNABLE_PARAM(noisyPcmBonus, 56, 0, 2048, 30)

    SP_TUNABLE_PARAM(butterflyAgeingWeight, 813, 0, 1024, 80)
    SP_TUNABLE_PARAM(pieceToAgeingWeight, 822, 0, 1024, 80)

    SP_TUNABLE_PARAM(butterflyUpdateWeight, 953, 512, 2048, 76)
    SP_TUNABLE_PARAM(pieceToUpdateWeight, 958, 512, 2048, 76)

    SP_TUNABLE_PARAM(cont1UpdateWeight, 1132, 512, 2048, 76)
    SP_TUNABLE_PARAM(cont2UpdateWeight, 1103, 512, 2048, 76)
    SP_TUNABLE_PARAM(cont4UpdateWeight, 900, 512, 2048, 76)
    SP_TUNABLE_PARAM(cont6UpdateWeight, 1004, 512, 2048, 76)

    SP_TUNABLE_PARAM(contBaseButterflyWeight, 229, 0, 4096, 100)
    SP_TUNABLE_PARAM(contBasePieceToWeight, 93, 0, 4096, 100)
    SP_TUNABLE_PARAM(contBaseCont1Weight, 860, 0, 4096, 100)
    SP_TUNABLE_PARAM(contBaseCont2Weight, 976, 0, 4096, 100)
    SP_TUNABLE_PARAM(contBaseCont4Weight, 480, 0, 4096, 100)
    SP_TUNABLE_PARAM(contBaseCont6Weight, 337, 0, 4096, 100)

    SP_TUNABLE_PARAM(standPatFailFirmT, 597, 0, 1024, 51)

    SP_TUNABLE_PARAM(qsearchFpMargin, 146, 50, 400, 17)
    SP_TUNABLE_PARAM(qsearchSeeThreshold, -70, -2000, 200, 30)

    SP_TUNABLE_PARAM(threadWeightScoreOffset, 11, 0, 20, 1)

#undef SP_TUNABLE_PARAM
#undef SP_TUNABLE_PARAM_CALLBACK
#undef SP_TUNABLE_ASSERTS
} // namespace stormphrax::tunable
