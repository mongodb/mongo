// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/query/compiler/optimizer/cost_based_ranker/estimates_storage.h"
#include "mongo/db/query/compiler/physical_model/query_solution/query_solution.h"
#include "mongo/db/query/q_error_recorder.h"
#include "mongo/db/query/stage_builder/classic_stage_builder.h"
#include "mongo/util/modules.h"

#include <memory>

namespace mongo {

class OperationContext;
class PlanStage;

namespace sbe {
class PlanStage;
}  // namespace sbe

/**
 * Builds a q-error recorder for a classic plan, or returns null when this plan can contribute
 * nothing: q-error is disabled, the plan was not ranked by the cost-based ranker, there are no
 * estimates, or no measurable node has one.
 *
 * 'root' and the stages beneath it must outlive the recorder. They are owned by the same
 * PlanExecutor that owns the PlanExplainer the recorder is attached to, so that holds by
 * construction.
 *
 * Neither 'planStageQsnMap' nor 'estimates' is retained: everything needed is resolved here.
 */
std::unique_ptr<QErrorRecorder> makeClassicQErrorRecorder(
    OperationContext* opCtx,
    const PlanStage* root,
    const stage_builder::PlanStageToQsnMap& planStageQsnMap,
    const cost_based_ranker::EstimateMap& estimates);

/**
 * Builds a q-error recorder for an SBE plan, or returns null for the same reasons as
 * 'makeClassicQErrorRecorder'. 'root' and 'solution' must outlive the recorder; 'estimates' is
 * not retained.
 */
std::unique_ptr<QErrorRecorder> makeSbeQErrorRecorder(
    OperationContext* opCtx,
    const sbe::PlanStage* root,
    const QuerySolution* solution,
    const cost_based_ranker::EstimateMap& estimates);

}  // namespace mongo
