// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/exec/agg/search/internal_search_id_lookup_local_read_executor.h"

#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/curop_failpoint_helpers.h"
#include "mongo/db/curop_metrics.h"
#include "mongo/db/exec/agg/pipeline_builder.h"
#include "mongo/db/pipeline/expression_context.h"
#include "mongo/db/pipeline/pipeline.h"
#include "mongo/db/pipeline/pipeline_factory.h"
#include "mongo/db/query/multiple_collection_accessor.h"
#include "mongo/logv2/log.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/scopeguard.h"
#include "mongo/util/str.h"
#include "mongo/util/timer.h"

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQuery

namespace mongo::exec::agg {

MONGO_FAIL_POINT_DEFINE(hangAfterAcquiringCollectionResourcesInInternalSearchIdLookup);

namespace {

/**
 * RAII guard that forces a shard-filter stage onto any query executor planned against the given
 * ExpressionContext while it is alive, then restores the previous setting. Because the
 * id-lookup sub-pipeline shares its ExpressionContext with the outer pipeline, the flag must not
 * outlive the attach (and planning) it is intended for.
 */
class ScopedForceShardFilter {
public:
    explicit ScopedForceShardFilter(const boost::intrusive_ptr<ExpressionContext>& expCtx)
        : _expCtx(expCtx), _restore(expCtx->forceShardFilter()) {
        _expCtx->setForceShardFilter(true);
    }
    ~ScopedForceShardFilter() {
        _expCtx->setForceShardFilter(_restore);
    }

private:
    boost::intrusive_ptr<ExpressionContext> _expCtx;
    bool _restore;
};

}  // namespace

SingleDocumentLookupExecutor::LookupResult InternalSearchIdLookUpLocalReadExecutor::performLookup(
    const boost::intrusive_ptr<ExpressionContext>& expCtx,
    const SingleDocumentLookupTarget& target,
    const Document& documentKey,
    boost::optional<Timestamp> afterClusterTime) {
    // $search idLookup always sends a name-keyed target; a UUID-keyed one is a programming error.
    tassert(13996804, "idLookup cannot serve a UUID-keyed target", !target.isUUIDKeyed());
    Timer timer;
    // Find the document by performing a local read.
    pipeline_factory::MakePipelineOptions pipelineOpts;
    pipelineOpts.attachCursorSource = false;
    pipelineOpts.desugar = true;
    auto pipeline =
        pipeline_factory::makePipeline({BSON("$match" << documentKey)}, expCtx, pipelineOpts);

    if (_viewPipeline) {
        // When search query is being run on a view, we append the view pipeline to the end of the
        // idLookup's subpipeline. This allows idLookup to retrieve the full/unmodified documents
        // (from the _id values returned by mongot), apply the view's data transforms, and pass said
        // transformed documents through the rest of the user pipeline.
        pipeline->appendPipeline(
            pipeline_factory::makePipeline(*_viewPipeline, expCtx, pipelineOpts));
    }

    // Scope ScopedSetShardRole to ensure it's cleaned up before any future execution.
    {
        _catalogResourceHandle->acquire(expCtx->getOperationContext());
        ScopeGuard releaseBlock([&] {
            _catalogResourceHandle->release();

            // release() opened a non-ticketed interval; immediately close it to suppress it. Time
            // between consecutive local id lookups includes mongot network I/O (not local server
            // work) and must not be counted. The interval for subsequent in-memory stages is opened
            // explicitly when the search source is exhausted.
            auto* opCtx = expCtx->getOperationContext();
            closeAggNonTicketedIntervalIfOpen(getAggNonTicketedIntervalTracker(opCtx), opCtx);
        });

        if (MONGO_unlikely(
                hangAfterAcquiringCollectionResourcesInInternalSearchIdLookup.shouldFail())) {
            CurOpFailpointHelpers::waitWhileFailPointEnabled(
                &hangAfterAcquiringCollectionResourcesInInternalSearchIdLookup,
                expCtx->getOperationContext(),
                "hangAfterAcquiringCollectionResourcesInInternalSearchIdLookup",
                []() {
                    LOGV2(13763700,
                          "Hanging aggregation after acquiring collection resources in "
                          "'$_internalSearchIdLookup' local read");
                });
        }

        auto collection = _catalogResourceHandle->getCollection();
        // This never-routed local _id lookup must drop orphans physically present on the shard but
        // no longer owned (e.g. left behind by a chunk migration).
        ScopedForceShardFilter forceShardFilter{expCtx};
        pipeline =
            expCtx->getMongoProcessInterface()->attachCursorSourceToPipelineForLocalReadWithCatalog(
                std::move(pipeline),
                MultipleCollectionAccessor{collection},
                _catalogResourceHandle);
    }

    auto execPipeline = buildPipeline(pipeline->freeze());
    auto result = execPipeline->getNext();
    if (auto next = execPipeline->getNext()) {
        uasserted(ErrorCodes::TooManyMatchingDocuments,
                  str::stream() << "found more than one document with document key "
                                << documentKey.toString() << ": [" << result->toString() << ", "
                                << next->toString() << "]");
    }

    if (_planSummaryStatsSink) {
        execPipeline->accumulatePlanSummaryStats(*_planSummaryStatsSink);
    }

    if (!result) {
        _recorder.recordNotFound(timer.elapsed());
        return {LookupResult::HandledStatus::kDocumentNotFound, boost::none};
    }
    _recorder.recordFound(timer.elapsed());
    return {LookupResult::HandledStatus::kDocumentFound, std::move(result)};
}

}  // namespace mongo::exec::agg
