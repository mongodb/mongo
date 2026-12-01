// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/stage_builder/sbe/builder.h"
#include "mongo/db/query/stage_builder/sbe/sbexpr_helpers.h"
#include "mongo/util/processinfo.h"

#include <algorithm>

namespace mongo::stage_builder {

/**
 * Translates a 'ExchangeNode' QSN into a sbe::PlanStage tree.
 */
std::pair<SbStage, PlanStageSlots> SlotBasedStageBuilder::buildExchange(
    const QuerySolutionNode* root, const PlanStageReqs& reqs) {

    auto exchangeNode = static_cast<const ExchangeNode*>(root);

    const auto& childNode = exchangeNode->children[0].get();

    auto [stage, outputs] = build(childNode, reqs);

    // Running more threads than there are cores available to the process is counterproductive, so
    // cap the degree of parallelism accordingly.
    const size_t dop =
        std::min<size_t>(_state.expCtx->getQueryKnobConfiguration().getMaxDegreeOfParallelism(),
                         ProcessInfo::getNumAvailableCores());

    uassert(ErrorCodes::UnsupportedParallelPlan,
            "Parallel execution requires a degree of parallelism of at least 2",
            dop >= 2);

    if (exchangeNode->isGather()) {
        uassert(ErrorCodes::UnsupportedParallelPlan,
                "Unsupported Exchange Merge Gather node",
                exchangeNode->providedSorts().getBaseSortPattern().isEmpty());

        // ExchangeGather is a binding reflector: only the slots passed as 'inputVals' are visible
        // to the parent stage, so forward every slot the parent requires.
        auto inputVals = getSlotsToForward(_state, reqs, outputs);
        outputs.clearNonRequiredSlots(reqs);

        SbBuilder b(_state, root->nodeId());
        stage = b.makeExchangeGather(std::move(stage), inputVals, dop);
    } else {
        uasserted(ErrorCodes::UnsupportedParallelPlan,
                  str::stream() << "Unsupported Exchange node: "
                                << routingModeName(exchangeNode->routing));
    }

    return std::make_pair(std::move(stage), std::move(outputs));
}

}  // namespace mongo::stage_builder
