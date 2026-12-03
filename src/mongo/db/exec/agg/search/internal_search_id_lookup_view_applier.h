// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/bson/bsonobj.h"
#include "mongo/db/exec/agg/exec_pipeline.h"
#include "mongo/db/exec/agg/queue_stage.h"
#include "mongo/db/exec/document_value/document.h"
#include "mongo/db/pipeline/expression_context.h"
#include "mongo/db/pipeline/pipeline.h"
#include "mongo/util/modules.h"

#include <cstddef>
#include <memory>
#include <vector>

#include <boost/optional/optional.hpp>
#include <boost/smart_ptr/intrusive_ptr.hpp>

namespace mongo::exec::agg {

/**
 * Applies a view pipeline after $_internalSearchIdLookup fetches base documents with batched SBE
 * lookups.
 *
 * Accepts parsed and optimized pipelines containing only $match (without $text) and single-document
 * transformations, such as $addFields and $set. These stages produce at most one output per input
 * and keep no state across documents.
 *
 * The logical pipeline is parsed once and holds no memory trackers. apply() builds executable
 * stages from it on first use and reuses them until dispose(). Their memory trackers retain raw
 * pointers to the current operation's tracker, so the caller must call dispose() before the
 * operation changes. The next apply() builds them again.
 */
class InternalSearchIdLookUpViewApplier {
public:
    /**
     * Parses, desugars and optimizes a non-empty 'viewPipeline' with 'expCtx'. Returns nullptr for
     * views with a stage name that cannot parse to a supported stage (this includes mongot stages)
     * and views containing unsupported stages after optimization. Only the second case parses the
     * view. The caller must apply those views through the local-read executor.
     */
    static std::unique_ptr<InternalSearchIdLookUpViewApplier> make(
        const boost::intrusive_ptr<ExpressionContext>& expCtx,
        const std::vector<BSONObj>& viewPipeline);

    InternalSearchIdLookUpViewApplier(const InternalSearchIdLookUpViewApplier&) = delete;
    InternalSearchIdLookUpViewApplier& operator=(const InternalSearchIdLookUpViewApplier&) = delete;

    /**
     * Runs 'base' through the view stages. Builds the executable stages first if they do not exist.
     * Returns the transformed document, or boost::none if a view $match dropped it.
     */
    boost::optional<Document> apply(Document base);

    /**
     * Disposes and destroys the executable stages. The next apply() builds them again.
     */
    void dispose();

    /**
     * Test-only: number of times apply() built the executable stages.
     */
    size_t executableStagesBuilt_forTest() const {
        return _executableStagesBuilt;
    }

    /**
     * Test-only: whether the executable stages currently exist.
     */
    bool hasExecutableStages_forTest() const {
        return _execPipeline != nullptr;
    }

private:
    explicit InternalSearchIdLookUpViewApplier(std::unique_ptr<mongo::Pipeline> viewPipeline);

    // The parsed and optimized view pipeline, preceded by an empty $queue and frozen. apply()
    // builds '_execPipeline' from it.
    std::unique_ptr<mongo::Pipeline> _viewPipeline;

    // Executable stages built from '_viewPipeline'. Null until the first apply(), and after
    // dispose().
    std::unique_ptr<exec::agg::Pipeline> _execPipeline;

    // First stage of '_execPipeline', which owns it. Null when '_execPipeline' is null.
    QueueStage* _queue = nullptr;

    size_t _executableStagesBuilt = 0;
};

}  // namespace mongo::exec::agg
