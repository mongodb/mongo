// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/query_stats/join_optimization_stats_entry.h"

#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/query/query_stats/supplemental_metrics_stats.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/ctype.h"

#include <map>
#include <memory>
#include <string>
#include <string_view>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQuery

namespace mongo::query_stats {
namespace {

// The name of the reason-count section in the output.
constexpr auto kFallbackReasonSection = "fallbackReasons";

/**
 * Appends a reason-count section, omitting it entirely when no reason was ever recorded.
 */
void appendReasonCounts(BSONObjBuilder& builder,
                        std::string_view sectionName,
                        const std::map<join_ordering::JoinFallbackReason, int64_t>& counts) {
    if (counts.empty()) {
        return;
    }
    BSONObjBuilder sectionBuilder{builder.subobjStart(sectionName)};
    for (const auto& [reason, count] : counts) {
        sectionBuilder.append(join_ordering::toReasonName(reason), static_cast<long long>(count));
    }
}

void combineBool(AggregatedBool& counts, const AggregatedBool& other) {
    counts.trueCount += other.trueCount;
    counts.falseCount += other.falseCount;
}

void combineReasonCounts(std::map<join_ordering::JoinFallbackReason, int64_t>& counts,
                         const std::map<join_ordering::JoinFallbackReason, int64_t>& other) {
    for (const auto& [reason, count] : other) {
        counts[reason] += count;
    }
}

}  // namespace

void JoinOptimizationStatsEntry::appendTo(BSONObjBuilder& builder) const {
    BSONObjBuilder metricsEntryBuilder = builder.subobjStart(toStringData(metricType));
    metricsEntryBuilder.append("updateCount", static_cast<long long>(updateCount));
    joinOptimizable.appendTo(metricsEntryBuilder, "joinOptimizable");
    appendReasonCounts(metricsEntryBuilder, kFallbackReasonSection, fallbackReasonCounts);
    joinOptRetried.appendTo(metricsEntryBuilder, "joinOptRetried");
    numNamespaces.appendTo(metricsEntryBuilder, "numNamespaces");
    numLookupsInSuffix.appendTo(metricsEntryBuilder, "numLookupsInSuffix");
    numSuffixSourcesPushedToSbe.appendTo(metricsEntryBuilder, "numSuffixSourcesPushedToSbe");
    numResidualClassicSources.appendTo(metricsEntryBuilder, "numResidualClassicSources");
    numJoinGraphNodes.appendTo(metricsEntryBuilder, "numJoinGraphNodes");
    numSyntacticEdges.appendTo(metricsEntryBuilder, "numSyntacticEdges");
    numInferredEdges.appendTo(metricsEntryBuilder, "numInferredEdges");
    numSyntacticExprJoinPredicates.appendTo(metricsEntryBuilder, "numSyntacticExprJoinPredicates");
    numSyntacticEqJoinPredicates.appendTo(metricsEntryBuilder, "numSyntacticEqJoinPredicates");
    numInferredEqJoinPredicates.appendTo(metricsEntryBuilder, "numInferredEqJoinPredicates");
    numInferredSingleTablePredicates.appendTo(metricsEntryBuilder,
                                              "numInferredSingleTablePredicates");
    isClique.appendTo(metricsEntryBuilder, "isClique");
    isStar.appendTo(metricsEntryBuilder, "isStar");
    isCycle.appendTo(metricsEntryBuilder, "isCycle");
    isChain.appendTo(metricsEntryBuilder, "isChain");
    joinModelingTimeMicros.appendTo(metricsEntryBuilder, "joinModelingTimeMicros");
    typeInferenceTimeMicros.appendTo(metricsEntryBuilder, "typeInferenceTimeMicros");
    numTypeInferenceRequests.appendTo(metricsEntryBuilder, "numTypeInferenceRequests");
    numNonArrayTypeInferenceRequests.appendTo(metricsEntryBuilder,
                                              "numNonArrayTypeInferenceRequests");
    sbeLoweringTimeMicros.appendTo(metricsEntryBuilder, "sbeLoweringTimeMicros");
    if (planEnumerationMetrics) {
        metricsEntryBuilder.append(
            "numPlanEnumerations",
            static_cast<long long>(planEnumerationMetrics->numPlanEnumerations));
        planEnumerationMetrics->numPlansEnumerated.appendTo(metricsEntryBuilder,
                                                            "numPlansEnumerated");
        planEnumerationMetrics->numHashJoins.appendTo(metricsEntryBuilder, "numHashJoins");
        planEnumerationMetrics->numIndexedNestedLoopJoins.appendTo(metricsEntryBuilder,
                                                                   "numIndexedNestedLoopJoins");
        planEnumerationMetrics->numNestedLoopJoins.appendTo(metricsEntryBuilder,
                                                            "numNestedLoopJoins");
        planEnumerationMetrics->numFinalPlanHashJoins.appendTo(metricsEntryBuilder,
                                                               "numFinalPlanHashJoins");
        planEnumerationMetrics->numFinalPlanIndexedNestedLoopJoins.appendTo(
            metricsEntryBuilder, "numFinalPlanIndexedNestedLoopJoins");
        planEnumerationMetrics->numFinalPlanNestedLoopJoins.appendTo(metricsEntryBuilder,
                                                                     "numFinalPlanNestedLoopJoins");
        planEnumerationMetrics->numJoinNodesRejectedByCost.appendTo(metricsEntryBuilder,
                                                                    "numJoinNodesRejectedByCost");
        planEnumerationMetrics->numMemoizedNodes.appendTo(metricsEntryBuilder, "numMemoizedNodes");
        planEnumerationMetrics->winningPlanCost.appendTo(metricsEntryBuilder, "winningPlanCost");
        planEnumerationMetrics->numSamplingCalls.appendTo(metricsEntryBuilder, "numSamplingCalls");
        planEnumerationMetrics->numPersistentSamplesUsed.appendTo(metricsEntryBuilder,
                                                                  "numPersistentSamplesUsed");
        planEnumerationMetrics->numUniqueIndexesUsedForNDV.appendTo(metricsEntryBuilder,
                                                                    "numUniqueIndexesUsedForNDV");
        planEnumerationMetrics->numPersistentNDVStatsUsed.appendTo(metricsEntryBuilder,
                                                                   "numPersistentNDVStatsUsed");
        if (planEnumerationMetrics->numApproxLeafPagesUnavailable) {
            planEnumerationMetrics->numApproxLeafPagesUnavailable->appendTo(
                metricsEntryBuilder, "numApproxLeafPagesUnavailable");
        }
        planEnumerationMetrics->samplingTimeMicros.appendTo(metricsEntryBuilder,
                                                            "samplingTimeMicros");
        planEnumerationMetrics->cbrPlanningTimeMicros.appendTo(metricsEntryBuilder,
                                                               "cbrPlanningTimeMicros");
        planEnumerationMetrics->planEnumerationTimeMicros.appendTo(metricsEntryBuilder,
                                                                   "planEnumerationTimeMicros");
        planEnumerationMetrics->ceTimeMicros.appendTo(metricsEntryBuilder, "ceTimeMicros");
    }
}

void JoinOptimizationStatsEntry::updateStats(const SupplementalStatsEntry* other) {
    const JoinOptimizationStatsEntry* updateVal =
        dynamic_cast<const JoinOptimizationStatsEntry*>(other);
    tassert(11000100, "Unexpected type of statistic metric", updateVal != nullptr);
    combineBool(joinOptimizable, updateVal->joinOptimizable);
    combineBool(isClique, updateVal->isClique);
    combineBool(isStar, updateVal->isStar);
    combineBool(isCycle, updateVal->isCycle);
    combineBool(isChain, updateVal->isChain);
    combineReasonCounts(fallbackReasonCounts, updateVal->fallbackReasonCounts);
    combineBool(joinOptRetried, updateVal->joinOptRetried);
    numNamespaces.combine(updateVal->numNamespaces);
    numLookupsInSuffix.combine(updateVal->numLookupsInSuffix);
    numSuffixSourcesPushedToSbe.combine(updateVal->numSuffixSourcesPushedToSbe);
    numResidualClassicSources.combine(updateVal->numResidualClassicSources);
    numJoinGraphNodes.combine(updateVal->numJoinGraphNodes);
    numSyntacticEdges.combine(updateVal->numSyntacticEdges);
    numInferredEdges.combine(updateVal->numInferredEdges);
    numSyntacticExprJoinPredicates.combine(updateVal->numSyntacticExprJoinPredicates);
    numSyntacticEqJoinPredicates.combine(updateVal->numSyntacticEqJoinPredicates);
    numInferredEqJoinPredicates.combine(updateVal->numInferredEqJoinPredicates);
    numInferredSingleTablePredicates.combine(updateVal->numInferredSingleTablePredicates);
    joinModelingTimeMicros.combine(updateVal->joinModelingTimeMicros);
    typeInferenceTimeMicros.combine(updateVal->typeInferenceTimeMicros);
    numTypeInferenceRequests.combine(updateVal->numTypeInferenceRequests);
    numNonArrayTypeInferenceRequests.combine(updateVal->numNonArrayTypeInferenceRequests);
    sbeLoweringTimeMicros.combine(updateVal->sbeLoweringTimeMicros);
    if (updateVal->planEnumerationMetrics) {
        const auto& other = *updateVal->planEnumerationMetrics;
        if (!planEnumerationMetrics) {
            planEnumerationMetrics = other;
        } else {
            planEnumerationMetrics->numPlanEnumerations += other.numPlanEnumerations;
            planEnumerationMetrics->numPlansEnumerated.combine(other.numPlansEnumerated);
            planEnumerationMetrics->numHashJoins.combine(other.numHashJoins);
            planEnumerationMetrics->numIndexedNestedLoopJoins.combine(
                other.numIndexedNestedLoopJoins);
            planEnumerationMetrics->numNestedLoopJoins.combine(other.numNestedLoopJoins);
            planEnumerationMetrics->numFinalPlanHashJoins.combine(other.numFinalPlanHashJoins);
            planEnumerationMetrics->numFinalPlanIndexedNestedLoopJoins.combine(
                other.numFinalPlanIndexedNestedLoopJoins);
            planEnumerationMetrics->numFinalPlanNestedLoopJoins.combine(
                other.numFinalPlanNestedLoopJoins);
            planEnumerationMetrics->numJoinNodesRejectedByCost.combine(
                other.numJoinNodesRejectedByCost);
            planEnumerationMetrics->numMemoizedNodes.combine(other.numMemoizedNodes);
            planEnumerationMetrics->winningPlanCost.combine(other.winningPlanCost);
            planEnumerationMetrics->numSamplingCalls.combine(other.numSamplingCalls);
            planEnumerationMetrics->numPersistentSamplesUsed.combine(
                other.numPersistentSamplesUsed);
            planEnumerationMetrics->numUniqueIndexesUsedForNDV.combine(
                other.numUniqueIndexesUsedForNDV);
            planEnumerationMetrics->numPersistentNDVStatsUsed.combine(
                other.numPersistentNDVStatsUsed);
            if (other.numApproxLeafPagesUnavailable) {
                if (planEnumerationMetrics->numApproxLeafPagesUnavailable) {
                    planEnumerationMetrics->numApproxLeafPagesUnavailable->combine(
                        *other.numApproxLeafPagesUnavailable);
                } else {
                    planEnumerationMetrics->numApproxLeafPagesUnavailable =
                        other.numApproxLeafPagesUnavailable;
                }
            }
            planEnumerationMetrics->samplingTimeMicros.combine(other.samplingTimeMicros);
            planEnumerationMetrics->cbrPlanningTimeMicros.combine(other.cbrPlanningTimeMicros);
            planEnumerationMetrics->planEnumerationTimeMicros.combine(
                other.planEnumerationTimeMicros);
            planEnumerationMetrics->ceTimeMicros.combine(other.ceTimeMicros);
        }
    }
    updateCount++;
}

std::unique_ptr<SupplementalStatsEntry> JoinOptimizationStatsEntry::clone() const {
    return std::make_unique<JoinOptimizationStatsEntry>(*this);
}

}  // namespace mongo::query_stats
