/**
 *    Copyright (C) 2023-present MongoDB, Inc.
 *
 *    This program is free software: you can redistribute it and/or modify
 *    it under the terms of the Server Side Public License, version 1,
 *    as published by MongoDB, Inc.
 *
 *    This program is distributed in the hope that it will be useful,
 *    but WITHOUT ANY WARRANTY; without even the implied warranty of
 *    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *    Server Side Public License for more details.
 *
 *    You should have received a copy of the Server Side Public License
 *    along with this program. If not, see
 *    <http://www.mongodb.com/licensing/server-side-public-license>.
 *
 *    As a special exception, the copyright holders give permission to link the
 *    code of portions of this program with the OpenSSL library under certain
 *    conditions as described in each individual source file and distribute
 *    linked combinations including the program with the OpenSSL library. You
 *    must comply with the Server Side Public License in all respects for
 *    all of the code used other than as permitted herein. If you modify file(s)
 *    with this exception, you may extend this exception to your version of the
 *    file(s), but you are not obligated to do so. If you do not wish to do so,
 *    delete this exception statement from your version. If you delete this
 *    exception statement from all source files in the program, then also delete
 *    it in the license file.
 */

#include "mongo/db/query/query_knob_configuration.h"

namespace mongo {

QueryKnobConfiguration::QueryKnobConfiguration(const query_settings::QuerySettings& querySettings) {
    _sbeDisableGroupPushdownValue =
        internalQuerySlotBasedExecutionDisableGroupPushdown.loadRelaxed();
    _sbeDisableLookupPushdownValue =
        internalQuerySlotBasedExecutionDisableLookupPushdown.loadRelaxed();
    _sbeDisableTimeSeriesValue =
        internalQuerySlotBasedExecutionDisableTimeSeriesPushdown.loadRelaxed();

    _queryFrameworkControlValue = querySettings.getQueryFramework().value_or_eval([]() {
        return ServerParameterSet::getNodeParameterSet()
            ->get<QueryFrameworkControl>("internalQueryFrameworkControl")
            ->_data.get();
    });

    _planRankerMode = ServerParameterSet::getNodeParameterSet()
                          ->get<QueryPlanRankerMode>("internalQueryCBRCEMode")
                          ->_data.get();

    _planRankingStrategyForAutomaticQueryPlanRankerMode =
        ServerParameterSet::getNodeParameterSet()
            ->get<QueryPlanRankingStrategyForAutomaticQueryPlanRankerMode>(
                "automaticCEPlanRankingStrategy")
            ->_data.get();

    _samplingConfidenceInterval =
        ServerParameterSet::getNodeParameterSet()
            ->get<SamplingConfidenceInterval>("samplingConfidenceInterval")
            ->_data.get();

    _samplingCEMethod = ServerParameterSet::getNodeParameterSet()
                            ->get<CBRSamplingCEMethod>("internalQuerySamplingCEMethod")
                            ->_data.get();

    _numChunksForChunkBasedSampling = internalQueryNumChunksForChunkBasedSampling.load();
    _samplingMarginOfError = samplingMarginOfError.load();

    _sbeHashAggIncreasedSpillingMode =
        ServerParameterSet::getNodeParameterSet()
            ->get<SbeHashAggIncreasedSpillingMode>(
                "internalQuerySlotBasedExecutionHashAggIncreasedSpilling")
            ->_data.get();

    _planEvaluationMaxResults = internalQueryPlanEvaluationMaxResults.loadRelaxed();
    _plannerMaxIndexedSolutions = internalQueryPlannerMaxIndexedSolutions.loadRelaxed();
    _planEvaluationCollFraction = internalQueryPlanEvaluationCollFraction.load();
    _planTotalEvaluationCollFraction = internalQueryPlanTotalEvaluationCollFraction.load();
    _maxScansToExplodeValue = static_cast<size_t>(internalQueryMaxScansToExplode.loadRelaxed());
    _internalQuerySpillingMinAvailableDiskSpaceBytes =
        static_cast<int64_t>(internalQuerySpillingMinAvailableDiskSpaceBytes.loadRelaxed());
    _measureQueryExecutionTimeInNanoseconds =
        internalMeasureQueryExecutionTimeInNanoseconds.loadRelaxed();
    _useMultiplannerForSingleSolutions =
        internalQueryPlannerUseMultiplannerForSingleSolutions.loadRelaxed();

    _isJoinOrderingEnabled = internalEnableJoinOptimization.load();
    _randomJoinOrderSeed = internalRandomJoinOrderSeed.load();
    _joinReorderMode = ServerParameterSet::getNodeParameterSet()
                           ->get<JoinReorderMode>("internalJoinReorderMode")
                           ->_data.get();
    _joinPlanTreeShape = ServerParameterSet::getNodeParameterSet()
                             ->get<JoinPlanTreeShape>("internalJoinPlanTreeShape")
                             ->_data.get();
    _maxNodesInJoinGraph = internalMaxNodesInJoinGraph.load();
    _maxEdgesInJoinGraph = internalMaxEdgesInJoinGraph.load();
    _maxNumberNodesConsideredForImplicitEdges =
        internalMaxNumberNodesConsideredForImplicitEdges.load();
    _internalMaxGroupAccumulatorsInSbe = gInternalMaxGroupAccumulatorsInSbe.loadRelaxed();
    _enableJoinEnumerationHJOrderPruning = internalEnableJoinEnumerationHJOrderPruning.load();
    _enableJoinOptimizationUseIndexUniqueness =
        internalEnableJoinOptimizationUseIndexUniqueness.load();
    _joinMethod = ServerParameterSet::getNodeParameterSet()
                      ->get<ForcedJoinMethod>("internalJoinMethod")
                      ->_data.get();
    _enablePathArrayness = internalEnablePathArrayness.loadRelaxed();
    _enablePipelineOptimizationAdditionalTestingRules =
        internalEnablePipelineOptimizationAdditionalTestingRules.loadRelaxed();
    _operationResponseMaxMS = internalOperationResponseMaxMS.loadRelaxed();
    _internalJoinPlanSamplingSize = internalJoinPlanSamplingSize.loadRelaxed();
    _internalJoinEnumerateCollScanPlans = internalJoinEnumerateCollScanPlans.loadRelaxed();
    _minAllPlansEnumerationSubsetLevel = internalMinAllPlansEnumerationSubsetLevel.loadRelaxed();
    _maxAllPlansEnumerationSubsetLevel = internalMaxAllPlansEnumerationSubsetLevel.loadRelaxed();
    _joinSamplingCEMethod =
        ServerParameterSet::getNodeParameterSet()
            ->get<JoinSamplingCEMethod>("internalJoinOptimizationSamplingCEMethod")
            ->_data.get();
}

QueryFrameworkControlEnum QueryKnobConfiguration::getInternalQueryFrameworkControlForOp() const {
    return _queryFrameworkControlValue;
}

QueryPlanRankerModeEnum QueryKnobConfiguration::getPlanRankerMode() const {
    return _planRankerMode;
}

QueryPlanRankingStrategyForAutomaticQueryPlanRankerModeEnum
QueryKnobConfiguration::getPlanRankingStrategyForAutomaticQueryPlanRankerMode() const {
    return _planRankingStrategyForAutomaticQueryPlanRankerMode;
}

SamplingConfidenceIntervalEnum QueryKnobConfiguration::getConfidenceInterval() const {
    return _samplingConfidenceInterval;
}

SamplingCEMethodEnum QueryKnobConfiguration::getInternalQuerySamplingCEMethod() const {
    return _samplingCEMethod;
}

size_t QueryKnobConfiguration::getRandomJoinOrderSeed() const {
    return _randomJoinOrderSeed;
}

bool QueryKnobConfiguration::isJoinOrderingEnabled() const {
    return _isJoinOrderingEnabled;
}

JoinReorderModeEnum QueryKnobConfiguration::getJoinReorderMode() const {
    return _joinReorderMode;
}

JoinPlanTreeShapeEnum QueryKnobConfiguration::getJoinPlanTreeShape() const {
    return _joinPlanTreeShape;
}

size_t QueryKnobConfiguration::getMaxNodesInJoinGraph() const {
    return _maxNodesInJoinGraph;
}

size_t QueryKnobConfiguration::getMaxEdgesInJoinGraph() const {
    return _maxEdgesInJoinGraph;
}

size_t QueryKnobConfiguration::getMaxNumberNodesConsideredForImplicitEdges() const {
    return _maxNumberNodesConsideredForImplicitEdges;
}

bool QueryKnobConfiguration::getEnableJoinEnumerationHJOrderPruning() const {
    return _enableJoinEnumerationHJOrderPruning;
}

ForcedJoinMethodEnum QueryKnobConfiguration::getJoinMethod() const {
    return _joinMethod;
}

size_t QueryKnobConfiguration::getInternalJoinPlanSamplingSize() const {
    return _internalJoinPlanSamplingSize;
}

bool QueryKnobConfiguration::getInternalJoinEnumerateCollScanPlans() const {
    return _internalJoinEnumerateCollScanPlans;
}

size_t QueryKnobConfiguration::getInternalMinAllPlansEnumerationSubsetLevel() const {
    return _minAllPlansEnumerationSubsetLevel;
}

size_t QueryKnobConfiguration::getInternalMaxAllPlansEnumerationSubsetLevel() const {
    return _maxAllPlansEnumerationSubsetLevel;
}

bool QueryKnobConfiguration::getEnableJoinOptimizationUseIndexUniqueness() const {
    return _enableJoinOptimizationUseIndexUniqueness;
}

double QueryKnobConfiguration::getSamplingMarginOfError() const {
    return _samplingMarginOfError;
}

int64_t QueryKnobConfiguration::getNumChunksForChunkBasedSampling() const {
    return _numChunksForChunkBasedSampling;
}

SbeHashAggIncreasedSpillingModeEnum QueryKnobConfiguration::getSbeHashAggIncreasedSpillingMode()
    const {
    return _sbeHashAggIncreasedSpillingMode;
}


bool QueryKnobConfiguration::getSbeDisableGroupPushdownForOp() const {
    return _sbeDisableGroupPushdownValue;
}

bool QueryKnobConfiguration::getSbeDisableLookupPushdownForOp() const {
    return _sbeDisableLookupPushdownValue;
}

bool QueryKnobConfiguration::getSbeDisableTimeSeriesForOp() const {
    return _sbeDisableTimeSeriesValue;
}

bool QueryKnobConfiguration::isForceClassicEngineEnabled() const {
    return _queryFrameworkControlValue == QueryFrameworkControlEnum::kForceClassicEngine;
}

size_t QueryKnobConfiguration::getPlanEvaluationMaxResultsForOp() const {
    return _planEvaluationMaxResults;
}

size_t QueryKnobConfiguration::getPlannerMaxIndexedSolutions() const {
    return _plannerMaxIndexedSolutions;
}

double QueryKnobConfiguration::getPlanEvaluationCollFraction() const {
    return _planEvaluationCollFraction;
}

double QueryKnobConfiguration::getPlanTotalEvaluationCollFraction() const {
    return _planTotalEvaluationCollFraction;
}

size_t QueryKnobConfiguration::getMaxScansToExplodeForOp() const {
    return _maxScansToExplodeValue;
}

bool QueryKnobConfiguration::canPushDownFullyCompatibleStages() const {
    switch (_queryFrameworkControlValue) {
        case QueryFrameworkControlEnum::kForceClassicEngine:
        case QueryFrameworkControlEnum::kTrySbeRestricted:
            return false;
        case QueryFrameworkControlEnum::kTrySbeEngine:
            return true;
    }
    MONGO_UNREACHABLE;
}

int64_t QueryKnobConfiguration::getInternalQuerySpillingMinAvailableDiskSpaceBytes() const {
    return _internalQuerySpillingMinAvailableDiskSpaceBytes;
}

bool QueryKnobConfiguration::getMeasureQueryExecutionTimeInNanoseconds() const {
    return _measureQueryExecutionTimeInNanoseconds;
}

bool QueryKnobConfiguration::getUseMultiplannerForSingleSolutions() const {
    return _useMultiplannerForSingleSolutions;
}

int64_t QueryKnobConfiguration::getMaxGroupAccumulatorsInSbe() const {
    return _internalMaxGroupAccumulatorsInSbe;
}

bool QueryKnobConfiguration::getEnablePathArrayness() const {
    return _enablePathArrayness;
}

int64_t QueryKnobConfiguration::getOperationResponseMaxMS() const {
    return _operationResponseMaxMS;
}

bool QueryKnobConfiguration::getEnablePipelineOptimizationAdditionalTestingRules() const {
    return _enablePipelineOptimizationAdditionalTestingRules;
}

SamplingCEMethodEnum QueryKnobConfiguration::getInternalJoinOptimizationSamplingCEMethod() const {
    return _joinSamplingCEMethod;
}

}  // namespace mongo
