// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/bson/bsontypes.h"
#include "mongo/db/curop.h"
#include "mongo/db/exec/agg/change_stream_add_post_image_stage.h"
#include "mongo/db/exec/agg/change_stream_update_lookup_stage.h"
#include "mongo/db/exec/agg/document_source_to_stage_registry.h"
#include "mongo/db/exec/single_doc_lookup/aggregation_single_document_lookup_executor.h"
#include "mongo/db/exec/single_doc_lookup/collection_acquirer.h"
#include "mongo/db/exec/single_doc_lookup/express_single_document_lookup_executor.h"
#include "mongo/db/exec/single_doc_lookup/local_lookup_eligibility_factory_impl.h"
#include "mongo/db/exec/single_doc_lookup/sbe_single_document_lookup_executor.h"
#include "mongo/db/exec/single_doc_lookup/single_document_lookup_executor.h"
#include "mongo/db/exec/single_doc_lookup/single_document_lookup_stats.h"
#include "mongo/db/feature_flag.h"
#include "mongo/db/pipeline/change_stream.h"
#include "mongo/db/pipeline/change_stream_helpers.h"
#include "mongo/db/pipeline/document_source_change_stream_add_post_image.h"
#include "mongo/db/pipeline/expression_context.h"
#include "mongo/db/query/query_execution_knobs_gen.h"
#include "mongo/db/query/query_feature_flags_gen.h"
#include "mongo/db/query/query_knob_descriptors_execution.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/str.h"

#include <cstddef>
#include <memory>
#include <string_view>

namespace mongo {
namespace {

MONGO_FAIL_POINT_DEFINE(forceChangeStreamUpdateLookupEngine);

// Different engine types used for updateLookup. Can be enforced via failpoint
// 'forceChangeStreamUpdateLookupEngine'.
enum class ForcedUpdateLookupEngine { kNone, kAggregation, kSbe, kExpress };

/**
 * If the 'forceChangeStreamUpdateLookupEngine' failpoint is active, reads its "engine" data field
 * and returns the requested engine. Tests use this to pin updateLookup to a specific
 * single-document-lookup implementation. Returns kNone when the failpoint is inactive.
 */
ForcedUpdateLookupEngine getForcedUpdateLookupEngine() {
    using namespace std::literals::string_view_literals;
    if (auto scoped = forceChangeStreamUpdateLookupEngine.scoped(); scoped.isActive()) {
        const auto& data = scoped.getData();
        if (auto elem = data.getField("engine"sv); elem.ok() && elem.type() == BSONType::string) {
            std::string_view engine = elem.valueStringData();
            if (engine == "aggregation"sv) {
                return ForcedUpdateLookupEngine::kAggregation;
            } else if (engine == "sbe"sv) {
                return ForcedUpdateLookupEngine::kSbe;
            } else if (engine == "express"sv) {
                return ForcedUpdateLookupEngine::kExpress;
            }
            uasserted(ErrorCodes::BadValue,
                      str::stream() << "Unsupported updateLookup engine '" << engine
                                    << "' in forceChangeStreamUpdateLookupEngine failpoint");
        }
    }
    return ForcedUpdateLookupEngine::kNone;
}

/**
 * Computes the batch limits for the updateLookup stage. Batching only pays off behind a caching
 * executor, which is the collection-level SBE path; database- and cluster-wide streams run Express
 * (acquires per event, so a larger batch buys nothing) and stay batch-of-one. With the optimization
 * off the stage runs batch-of-one too, so its resume and latency behaviour stays byte-for-byte
 * master regardless of the batch-size knob (raised only by tests). The byte budgets always come
 * from their knobs.
 */
exec::agg::BatchedEnrichmentStage::Limits buildUpdateLookupLimits(
    const QueryKnobConfiguration& queryKnobsConfig, bool isOptimized, bool isCollectionStream) {
    const bool shouldBatch = isOptimized && isCollectionStream;
    return exec::agg::BatchedEnrichmentStage::Limits{
        .maxInputEvents = shouldBatch
            ? static_cast<size_t>(queryKnobsConfig.getChangeStreamUpdateLookupMaxBatchSize())
            : 1,
        .maxInputBytes =
            static_cast<size_t>(queryKnobsConfig.getChangeStreamUpdateLookupMaxInputBytes()),
        .maxOutputBytes =
            static_cast<size_t>(queryKnobsConfig.getChangeStreamUpdateLookupMaxOutputBytes())};
}

/**
 * Builds the SingleDocumentLookupExecutor for the updateLookup stage.
 *
 * With the optimization on, the primary strategy depends on the change-stream scope:
 * - Collection-level streams have a fixed lookup namespace, so they use the SBE executor: it
 *   compiles a parameterized '{_id: <value>}' plan once and reuses it across events (rebinding the
 *   _id slot), with the acquisition cached across the batch window.
 * - Database- and cluster-wide streams look up a different namespace per event, so a cached plan
 *   buys nothing; they use the Express point-read executor.
 * Both primaries fall back to the routed Aggregation executor when they decline.
 */
std::unique_ptr<exec::agg::SingleDocumentLookupExecutor> buildUpdateLookupExecutor(
    OperationContext* opCtx,
    bool isOptimized,
    ForcedUpdateLookupEngine forcedEngine,
    bool isCollectionStream) {
    using namespace exec::agg;

    auto aggExecutor = std::make_unique<AggregationSingleDocumentLookupExecutor>(
        exec::SingleDocumentLookupStatsRecorder::makeUpdateLookupAggregationRecorder());

    // Forced aggregation disables the optimized path and runs the universal fallback directly.
    if (forcedEngine == ForcedUpdateLookupEngine::kAggregation || !isOptimized) {
        return aggExecutor;
    }

    // Record the effective wiring on this operation so it rides onto the ClientCursor. The getMore
    // precondition uses it to kill-and-resume the cursor if the flag is later turned off.
    CurOp::get(opCtx)->debug().usesOptimizedUpdateLookup = true;

    LocalLookupEligibilityFactoryImpl eligibilityFactory;
    auto makeSbeExecutor = [&] {
        return std::make_unique<SbeSingleDocumentLookupExecutor>(
            std::make_unique<OnDemandCollectionAcquirer>(),
            eligibilityFactory.makeLocalLookupEligibility(opCtx),
            exec::SingleDocumentLookupStatsRecorder::makeUpdateLookupSbeRecorder());
    };
    auto makeExpressExecutor = [&] {
        return std::make_unique<ExpressSingleDocumentLookupExecutor>(
            std::make_unique<OnDemandCollectionAcquirer>(),
            eligibilityFactory.makeLocalLookupEligibility(opCtx),
            exec::SingleDocumentLookupStatsRecorder::makeUpdateLookupExpressRecorder());
    };

    // When the failpoint forces a specific engine, install it as the sole executor so tests can
    // observe the selected engine via serverStatus metrics without fallback interference.
    if (forcedEngine == ForcedUpdateLookupEngine::kSbe) {
        return makeSbeExecutor();
    }
    if (forcedEngine == ForcedUpdateLookupEngine::kExpress) {
        return makeExpressExecutor();
    }

    std::unique_ptr<SingleDocumentLookupExecutor> primary;
    if (isCollectionStream) {
        primary = makeSbeExecutor();
    } else {
        primary = makeExpressExecutor();
    }

    return std::make_unique<PrimaryWithFallbackSingleDocumentLookupExecutor>(
        std::move(primary), std::move(aggExecutor));
}
}  // namespace

/**
 * Builds the execution stage for DocumentSourceChangeStreamAddPostImage. The post-image work is
 * split across two single-responsibility stages selected by the 'fullDocument' mode:
 * - 'updateLookup'                -> ChangeStreamUpdateLookupStage (look up the current document).
 * - 'required' / 'whenAvailable'  -> ChangeStreamAddPostImageStage (compute the post-image from the
 *                                    pre-image plus the oplog update modification).
 */
boost::intrusive_ptr<exec::agg::Stage> documentSourceChangeStreamAddPostImageToStageFn(
    const boost::intrusive_ptr<DocumentSource>& documentSource) {
    auto* changeStreamAddPostImageDS =
        dynamic_cast<DocumentSourceChangeStreamAddPostImage*>(documentSource.get());
    tassert(10561301,
            "expected 'DocumentSourceChangeStreamAddPostImage' type",
            changeStreamAddPostImageDS);

    if (changeStreamAddPostImageDS->isUpdateLookup()) {
        const auto& expCtx = changeStreamAddPostImageDS->getExpCtx();
        auto ifrCtx = expCtx->getIfrContext();
        const auto forcedEngine = getForcedUpdateLookupEngine();
        const bool isOptimizationEnabled = ifrCtx &&
            ifrCtx->getSavedFlagValue(feature_flags::gFeatureFlagChangeStreamOptimizedUpdateLookup);
        const bool isOptimized =
            isOptimizationEnabled && forcedEngine != ForcedUpdateLookupEngine::kAggregation;
        const bool isCollectionStream =
            ChangeStream::getChangeStreamType(expCtx->getNamespaceString()) ==
            ChangeStreamType::kCollection;

        // A UUID-keyed lookup needs the optimized path: it acquires the collection by UUID, which
        // the aggregation executor (the legacy path's only strategy) cannot do. Reject the stream
        // here, at construction, rather than failing every lookup later.
        if (const auto& spec = expCtx->getChangeStreamSpec(); spec &&
            change_stream::effectiveUpdateLookupTarget(*spec) == UpdateLookupTargetEnum::kUUID) {
            uassert(13996803,
                    "updateLookupTarget=uuid requires the optimized updateLookup path",
                    isOptimizationEnabled);
        }

        return make_intrusive<exec::agg::ChangeStreamUpdateLookupStage>(
            changeStreamAddPostImageDS->kStageName,
            expCtx,
            buildUpdateLookupExecutor(
                expCtx->getOperationContext(), isOptimized, forcedEngine, isCollectionStream),
            buildUpdateLookupLimits(
                expCtx->getQueryKnobConfiguration(), isOptimized, isCollectionStream),
            exec::agg::BatchedEnrichmentStatsRecorder::makeChangeStreamUpdateLookupRecorder());
    }

    return make_intrusive<exec::agg::ChangeStreamAddPostImageStage>(
        changeStreamAddPostImageDS->kStageName,
        changeStreamAddPostImageDS->getExpCtx(),
        changeStreamAddPostImageDS->getFullDocument());
}

namespace exec::agg {
REGISTER_AGG_STAGE_MAPPING(_internalChangeStreamAddPostImage,
                           DocumentSourceChangeStreamAddPostImage::id,
                           documentSourceChangeStreamAddPostImageToStageFn)

}  // namespace exec::agg
}  // namespace mongo
