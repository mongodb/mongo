// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/exec/agg/lookup_stage.h"

#include "mongo/db/exec/agg/document_source_to_stage_registry.h"
#include "mongo/db/exec/agg/pipeline_builder.h"
#include "mongo/db/memory_tracking/operation_memory_usage_tracker.h"
#include "mongo/db/pipeline/document_source_sequential_document_cache.h"
#include "mongo/db/pipeline/expression_context_builder.h"
#include "mongo/db/pipeline/optimization/optimize.h"
#include "mongo/db/pipeline/pipeline_factory.h"
#include "mongo/db/pipeline/resolved_namespace.h"  // IWYU pragma: keep
#include "mongo/db/query/query_feature_flags_gen.h"
#include "mongo/db/query/stage_memory_limit_knobs/knobs.h"
#include "mongo/db/shard_role/shard_catalog/collection_catalog.h"
#include "mongo/db/shard_role/shard_catalog/raw_data_operation.h"
#include "mongo/db/views/pipeline_resolver.h"
#include "mongo/logv2/log.h"

#include <string_view>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQuery

namespace mongo {

boost::intrusive_ptr<exec::agg::Stage> documentSourceLookUpToStageFn(
    const boost::intrusive_ptr<DocumentSource>& documentSource) {
    auto* lookupDS = dynamic_cast<DocumentSourceLookUp*>(documentSource.get());

    tassert(10423100, "expected 'DocumentSourceLookUp' type", lookupDS);

    tassert(10423101,
            "if we have not absorbed a $unwind, we cannot absorb a $match",
            !lookupDS->_matchSrc || lookupDS->_unwindSrc);

    return make_intrusive<exec::agg::LookUpStage>(
        lookupDS->kStageName,
        lookupDS->getExpCtx(),
        lookupDS->getSubpipelineExpCtx(),
        lookupDS->getFromNs(),
        lookupDS->_fromNsIsAView,
        lookupDS->getAsField(),
        lookupDS->getLocalField(),
        lookupDS->getForeignField(),
        lookupDS->_fieldMatchPipelineIdx,
        lookupDS->_letVariables,
        lookupDS->_variables,
        lookupDS->_variablesParseState,
        lookupDS->hasPipeline(),
        lookupDS->hasUnwindSrc(),
        lookupDS->hasUnwindSrc() ? lookupDS->getUnwindSource()->indexPath()
                                 : boost::optional<FieldPath>(),
        lookupDS->hasUnwindSrc() && lookupDS->getUnwindSource()->preserveNullAndEmptyArrays(),
        lookupDS->getAdditionalFilter(),
        lookupDS->_sharedState);
}

namespace {
void addCacheStageAndOptimize(boost::intrusive_ptr<DocumentSource> source,
                              mongo::Pipeline& pipeline) {
    // The cache needs to see the full pipeline in its correct order in order to properly place
    // itself, therefore we are adding it to the end of the pipeline, and calling
    // optimizeContainer on the pipeline to ensure the rest of the pipeline is in its correct
    // order before optimizing the cache.
    // TODO SERVER-84113: We will no longer have separate logic based on if a cache is present
    // in optimizeAt(), so we can instead only add and optimize the cache after
    // optimizeContainer is called.
    pipeline.addFinalSource(std::move(source));

    auto& container = pipeline.getSources();

    pipeline_optimization::optimizeContainer(*pipeline.getContext(), &container);

    // We want to ensure the cache has been optimized prior to any calls to optimize().
    for (auto itr = container.begin(); itr != container.end();) {
        if (auto* sequentialCache =
                dynamic_cast<DocumentSourceSequentialDocumentCache*>(itr->get());
            sequentialCache && !sequentialCache->hasOptimizedPos()) {
            itr = sequentialCache->optimizeAt(itr, &container);
        } else {
            itr = std::next(itr);
        }
    }

    // Optimize the pipeline, with the cache in its correct position if it exists.
    pipeline_optimization::optimizeEachStage(*pipeline.getContext(), &container);
}

// Returns a callback (for MakePipelineOptions::resolveInvolvedNamespacesFn) that binds foreign-view
// info onto the (extension) stages of a $lookup subpipeline that targets a view. This only binds
// user stages and nested pipelines and skips the already-materialized view prefix.
//
// 'viewNss': the foreign namespace the subpipeline targets.
// 'application': describes how resolution should bind views recursively.
std::function<void(LiteParsedPipeline&)> makeLookupViewBinder(
    const boost::intrusive_ptr<ExpressionContext>& fromExpCtx,
    NamespaceString viewNss,
    size_t viewPrefixLength,
    PipelineResolver::ViewApplication application) {
    return [fromExpCtx, viewNss = std::move(viewNss), viewPrefixLength, application](
               LiteParsedPipeline& liteParsedPipeline) {
        const auto& resolvedNamespaces = fromExpCtx->getResolvedNamespaces();
        auto it = resolvedNamespaces.find(viewNss);
        if (it == resolvedNamespaces.end() || !it->second.isInvolvedNamespaceAView()) {
            return;
        }
        tassert(13637000,
                "View prefix length exceeds the reparsed subpipeline stage count",
                viewPrefixLength <= liteParsedPipeline.getStages().size());
        PipelineResolver::resolveInvolvedNamespacesOnLiteParsedPipeline(
            &liteParsedPipeline,
            viewNss,
            resolvedNamespaces,
            application,
            /*bindOnlyStart=*/viewPrefixLength);
    };
}
}  // namespace

namespace exec::agg {

REGISTER_AGG_STAGE_MAPPING(lookup, DocumentSourceLookUp::id, documentSourceLookUpToStageFn);

LookUpStage::LookUpStage(std::string_view stageName,
                         const boost::intrusive_ptr<ExpressionContext>& pExpCtx,
                         boost::intrusive_ptr<ExpressionContext> fromExpCtx,
                         NamespaceString fromNs,
                         bool fromNsIsAView,
                         FieldPath as,
                         boost::optional<FieldPath> localField,
                         boost::optional<FieldPath> foreignField,
                         boost::optional<size_t> fieldMatchPipelineIdx,
                         std::vector<LetVariable> letVariables,
                         Variables variables,
                         VariablesParseState variablesParseState,
                         bool hasUserPipeline,
                         bool hasAbsorbedUnwindSrc,
                         boost::optional<FieldPath> unwindIndexPathField,
                         bool unwindPreserveNullsAndEmptyArrays,
                         BSONObj additionalFilter,
                         std::shared_ptr<LookUpSharedState> sharedState)
    : Stage(stageName, pExpCtx),
      _fromExpCtx(std::move(fromExpCtx)),
      _fromNs(std::move(fromNs)),
      _fromNsIsAView(fromNsIsAView),
      _as(std::move(as)),
      _localField(std::move(localField)),
      _foreignField(std::move(foreignField)),
      _fieldMatchPipelineIdx(std::move(fieldMatchPipelineIdx)),
      _letVariables(std::move(letVariables)),
      _variables(std::move(variables)),
      _variablesParseState(std::move(variablesParseState)),
      _hasUserPipeline(hasUserPipeline),
      _hasAbsorbedUnwindSrc(hasAbsorbedUnwindSrc),
      _unwindIndexPathField(std::move(unwindIndexPathField)),
      _unwindPreserveNullsAndEmptyArrays(unwindPreserveNullsAndEmptyArrays),
      _additionalFilter(additionalFilter.getOwned()),
      _sharedState(std::move(sharedState)),
      _memoryTracker(OperationMemoryUsageTracker::createSimpleMemoryUsageTrackerForStage(*pExpCtx)),
      _resultCache(makeResultCache(pExpCtx, hasUserPipeline)) {
    if (!hasLocalFieldForeignFieldJoin()) {
        // When local/foreignFields are included, we cannot enable the cache because the $match
        // is a correlated prefix that will not be detected. Here, local/foreignFields are absent,
        // so we enable the cache.
        _cache = std::make_shared<SequentialDocumentCache>(
            loadMemoryLimit(StageMemoryLimit::DocumentSourceLookupCacheSizeBytes)
                .get(pExpCtx->getOperationContext()));
    }
    if (feature_flags::gFeatureFlagQueryMemoryTracking.isEnabled() &&
        feature_flags::gFeatureFlagExpressionMemoryTracking.isEnabled()) {
        _expressionEvalCtx.tracker = &_memoryTracker;
    }
    _expressionEvalCtx.stageName = _commonStats.stageTypeStr;
}

LookupResultCache LookUpStage::makeResultCache(
    const boost::intrusive_ptr<ExpressionContext>& pExpCtx, bool hasUserPipeline) {
    // Use the result cache when:
    //   - We have a pure local/foreignField join with no let variables or pipeline, so foreign
    //     results for a given localField value never changes.
    //   - The `from` namespace is not a view, since the view definition could be non-deterministic.
    //        - View resolution is only done at parse-time when
    //          `featureFlagExtensionsInsideHybridSearch` is on. We gate on this flag for that
    //          reason.
    //   - The operation is not in a multi-document transaction, where a cached result could
    //     predate the transaction's own later writes to the foreign collection.
    //   - The stage is not executing on a router.
    //   - An optimized build is being used. This way we can maintain coverage of $lookup without
    //     the cache when kDebugBuild=true.
    auto ifrCtx = pExpCtx->getIfrContext();
    const bool hybridSearchFlagEnabled = ifrCtx &&
        ifrCtx->getSavedFlagValue(feature_flags::gFeatureFlagExtensionsInsideHybridSearch);
    auto* opCtx = pExpCtx->getOperationContext();
    const bool inMultiDocumentTransaction = opCtx && opCtx->inMultiDocumentTransaction();
    if (!hasLocalFieldForeignFieldJoin() || hasUserPipeline || !_letVariables.empty() ||
        !hybridSearchFlagEnabled || _fromNsIsAView || inMultiDocumentTransaction ||
        pExpCtx->getInRouter() || kDebugBuild) {
        return LookupResultCache::createDisabled();
    }

    const auto maxEntries =
        static_cast<size_t>(loadMemoryLimit(StageMemoryLimit::LookupStageResultCacheMaxEntries)
                                .get(pExpCtx->getOperationContext()));
    const auto maxEntrySizeBytes = static_cast<size_t>(
        loadMemoryLimit(StageMemoryLimit::LookupStageResultCacheMaxEntrySizeBytes)
            .get(pExpCtx->getOperationContext()));
    // A cache with no room for any entry is never usable; skip constructing a real one.
    if (maxEntries == 0 || maxEntrySizeBytes == 0) {
        return LookupResultCache::createDisabled();
    }

    return LookupResultCache(
        _fromExpCtx->getValueComparator(),
        &_memoryTracker,
        maxEntries,
        maxEntrySizeBytes,
        static_cast<size_t>(loadMemoryLimit(StageMemoryLimit::LookupStageResultCacheWarmupSize)
                                .get(pExpCtx->getOperationContext())),
        static_cast<size_t>(loadMemoryLimit(StageMemoryLimit::LookupStageResultCacheMinHitPercent)
                                .get(pExpCtx->getOperationContext())),
        static_cast<size_t>(
            loadMemoryLimit(StageMemoryLimit::LookupStageResultCacheFastBailoutMisses)
                .get(pExpCtx->getOperationContext())));
}

void LookUpStage::detachFromOperationContext() {
    if (_sharedState->execPipeline) {
        // We have a pipeline we're going to be executing across multiple calls to getNext(), so we
        // use Pipeline::detachFromOperationContext() to take care of updating
        // '_fromExpCtx->getOperationContext()'.
        tassert(10713704,
                "expecting '_sharedState->execPipeline' to be initialized when "
                "'_sharedState->pipeline' is initialized",
                _sharedState->execPipeline);
        _sharedState->execPipeline->detachFromOperationContext();
        _sharedState->pipeline->detachFromOperationContext();
        tassert(10713705,
                "expecting _fromExpCtx->getOperationContext() == nullptr",
                _fromExpCtx->getOperationContext() == nullptr);
    }
    if (_fromExpCtx) {
        _fromExpCtx->setOperationContext(nullptr);
    }
    if (_sharedState->resolvedIntrospectionPipeline) {
        _sharedState->resolvedIntrospectionPipeline->detachFromOperationContext();
    }
}

void LookUpStage::reattachToOperationContext(OperationContext* opCtx) {
    if (_sharedState->execPipeline) {
        // We have a pipeline we're going to be executing across multiple calls to getNext(), so we
        // use Pipeline::reattachToOperationContext() to take care of updating
        // '_fromExpCtx->getOperationContext()'.
        tassert(10713708,
                "expecting '_sharedState->execPipeline' to be initialized when "
                "'_sharedState->pipeline' is initialized",
                _sharedState->execPipeline);
        _sharedState->execPipeline->reattachToOperationContext(opCtx);
        _sharedState->pipeline->reattachToOperationContext(opCtx);
        tassert(10713709,
                "expecting _fromExpCtx->getOperationContext() == opCtx",
                _fromExpCtx->getOperationContext() == opCtx);
    }
    if (_fromExpCtx) {
        _fromExpCtx->setOperationContext(opCtx);
    }
    if (_sharedState->resolvedIntrospectionPipeline) {
        _sharedState->resolvedIntrospectionPipeline->reattachToOperationContext(opCtx);
    }
}

bool LookUpStage::validateOperationContext(const OperationContext* opCtx) const {
    if (getContext()->getOperationContext() != opCtx ||
        (_fromExpCtx && _fromExpCtx->getOperationContext() != opCtx)) {
        return false;
    }
    if (_sharedState->execPipeline &&
        !_sharedState->execPipeline->validateOperationContext(opCtx)) {
        return false;
    }
    if (_sharedState->resolvedIntrospectionPipeline &&
        !_sharedState->resolvedIntrospectionPipeline->validateOperationContext(opCtx)) {
        return false;
    }

    return true;
}

bool LookUpStage::usedDisk() const {
    return _sharedState->execPipeline && _sharedState->execPipeline->usedDisk();
}

Document LookUpStage::getExplainOutput(const query_shape::SerializationOptions& opts) const {
    auto doc = MutableDocument(Stage::getExplainOutput(opts));

    const PlanSummaryStats& stats = _stats.planSummaryStats;
    doc["totalDocsExamined"] = Value(static_cast<long long>(stats.totalDocsExamined));
    doc["totalKeysExamined"] = Value(static_cast<long long>(stats.totalKeysExamined));
    doc["collectionScans"] = Value(stats.collectionScans);
    std::vector<Value> indexesUsedVec;
    std::transform(stats.indexesUsed.begin(),
                   stats.indexesUsed.end(),
                   std::back_inserter(indexesUsedVec),
                   [](const std::string& idx) -> Value { return Value(idx); });
    doc["indexesUsed"] = Value{std::move(indexesUsedVec)};

    if (_expressionEvalCtx.tracker) {
        doc["expressionEvaluationPeakMemoryBytes"] = opts.serializeLiteral(
            static_cast<long long>(_expressionEvalCtx.tracker->peakTrackedMemoryBytes()));
    }

    return doc.freeze();
}

GetNextResult LookUpStage::doGetNext() {
    if (_hasAbsorbedUnwindSrc) {
        return unwindResult();
    }

    auto nextInput = pSource->getNext();
    if (!nextInput.isAdvanced()) {
        return nextInput;
    }

    auto inputDoc = nextInput.releaseDocument();

    // computeKey() internally checks isEnabled() before touching '_localField' (safe even when
    // '_localField' is unset, since the cache is guaranteed disabled in that case), so no separate
    // enabled-check is needed here.
    boost::optional<Value> resultCacheKey = _resultCache.computeKey(inputDoc, _localField);
    if (resultCacheKey) {
        if (auto cached = _resultCache.get(*resultCacheKey)) {
            MutableDocument output(std::move(inputDoc));
            output.setNestedField(_as, *cached);
            return output.freeze();
        }
    }

    std::unique_ptr<mongo::Pipeline> pipeline;
    std::unique_ptr<Pipeline> execPipeline;
    try {
        pipeline = buildPipeline(_fromExpCtx, inputDoc);
        execPipeline = exec::agg::buildPipeline(pipeline->freeze());
        LOGV2_DEBUG(
            9497000, 5, "Built pipeline", "pipeline"_attr = pipeline->serializeForLogging());
    } catch (const ExceptionFor<ErrorCategory::StaleShardVersionError>& ex) {
        // If lookup on a sharded collection is disallowed and the foreign collection is sharded,
        // throw a custom exception.
        if (auto staleInfo = ex.extraInfo<StaleConfigInfo>(); staleInfo &&
            staleInfo->getVersionWanted() &&
            staleInfo->getVersionWanted() != ShardVersion::UNTRACKED()) {
            uassert(3904800,
                    "Cannot run $lookup with a sharded foreign collection in a transaction",
                    foreignShardedLookupAllowed());
        }
        throw;
    }

    std::vector<Value> results;
    long long objsize = 0;
    const auto maxBytes = internalLookupStageIntermediateDocumentMaxSizeBytes.load();

    LOGV2_DEBUG(9497001, 5, "Beginning to iterate sub-pipeline");
    while (auto result = execPipeline->getNext()) {
        long long safeSum = 0;
        bool hasOverflowed = overflow::add(objsize, result->getApproximateSize(), &safeSum);
        uassert(4568,
                str::stream() << "Total size of documents in " << _fromNs.coll()
                              << " matching pipeline's $lookup stage exceeds " << maxBytes
                              << " bytes",

                !hasOverflowed && objsize <= maxBytes);
        objsize = safeSum;
        results.emplace_back(std::move(*result));
    }
    execPipeline->accumulatePlanSummaryStats(_stats.planSummaryStats);

    _stats.planSummaryStats.usedDisk = _stats.planSummaryStats.usedDisk || execPipeline->usedDisk();

    // Wrap the results in a Value once, up front, so that both the cache entry and the output
    // document can share it via cheap Value copies (refcount bumps) instead of each requiring an
    // independent O(N) copy/move of the underlying vector.
    Value resultsAsValue(std::move(results));

    if (resultCacheKey && _resultCache.isEnabled()) {
        _resultCache.put(*resultCacheKey, resultsAsValue, static_cast<size_t>(objsize));
    }

    MutableDocument output(std::move(inputDoc));
    output.setNestedField(_as, std::move(resultsAsValue));
    return output.freeze();
}

void LookUpStage::doDispose() {
    if (_sharedState->execPipeline) {
        _sharedState->execPipeline->accumulatePlanSummaryStats(_stats.planSummaryStats);
        _sharedState->execPipeline->reattachToOperationContext(pExpCtx->getOperationContext());
        _sharedState->execPipeline->dispose();
        _sharedState->execPipeline.reset();
    }
    if (_sharedState->pipeline) {
        _sharedState->pipeline.reset();
    }
    _pendingResultCacheEntry.reset();
    _cachedUnwindResults.reset();
    // unwindResult() reads the foreign pipeline whenever '_nextValue' is set, so it must not
    // outlive the pipeline.
    _nextValue.reset();
    _resultCache.disable();
}

std::unique_ptr<mongo::Pipeline> LookUpStage::buildPipelineFromViewDefinition(
    const boost::intrusive_ptr<ExpressionContext>& fromExpCtx,
    const NamespaceString& resolvedNs,
    const std::vector<BSONObj>& viewPipeline,
    bool attachCursorAfterOptimizing,
    ShardTargetingPolicy shardTargetingPolicy,
    std::function<void(mongo::Pipeline* pipeline)> optimizePipeline) {
    // If we find we're querying against a view, disable the result cache.
    _resultCache.disable();

    // We don't want to optimize or attach a cursor source here because we need to update
    // _sharedState->resolvedPipeline so we can reuse it on subsequent calls to getNext(), and we
    // may need to update _fieldMatchPipelineIdx as well in the case of a field join.
    auto opts = pipeline_factory::kDesugarOnly;
    opts.validator = mongo::lookupPipeValidator;

    // Store the original size before the view pipeline is prepended.
    size_t originalSize = _sharedState->resolvedPipeline.size();

    // Resolve the view definition.
    std::unique_ptr<mongo::Pipeline> resolvedPipeline =
        pipeline_factory::makePipelineFromViewDefinition(
            fromExpCtx,
            ResolvedNamespace{resolvedNs, viewPipeline},
            std::move(_sharedState->resolvedPipeline),
            opts,
            _fromNs);

    // Store the pipeline with resolved namespaces so that we only trigger this exception on the
    // first input document.
    query_shape::SerializationOptions wireOptsForResolvedStore{.isSerializingForRemoteDispatch =
                                                                   true};
    _sharedState->resolvedPipeline = resolvedPipeline->serializeToBson(wireOptsForResolvedStore);
    _sharedState->resolvedPipelineViewBinding = LookupResolvedPipelineViewBinding::kAlreadyBound;
    // Shift `viewBindingStart` by the number of new stages added to the resolved pipeline.
    _sharedState->viewBindingStart =
        _sharedState->viewBsonPrefixLen + (_sharedState->resolvedPipeline.size() - originalSize);
    _sharedState->viewBsonPrefixLen = _sharedState->viewBindingStart;

    LOGV2_DEBUG(3254800,
                3,
                "$lookup found view definition. ns: {namespace}, pipeline: {pipeline}. New "
                "$lookup sub-pipeline: {new_pipe}",
                logAttrs(resolvedNs),
                "pipeline"_attr = mongo::Pipeline::serializePipelineForLogging(viewPipeline),
                "new_pipe"_attr =
                    mongo::Pipeline::serializePipelineForLogging(_sharedState->resolvedPipeline));

    // The index of the field join match stage needs to be shifted forward by the number of
    // stages prepended from the view pipeline.
    if (hasLocalFieldForeignFieldJoin()) {
        // A concurrent downgrade may transform a timeseries collection into a view, potentially
        // causing multiple view kickbacks during the lifetime of $lookup. To handle these repeated
        // view kickbacks, we need to increment '_fieldMatchPipelineIdx' to preserve the previously
        // prepended view pipelines.
        // TODO SERVER-111172: Remove (if there is) any timeseries handling after 9.0 is LTS.
        _fieldMatchPipelineIdx = resolvedNs.isTimeseriesBucketsCollection()
            ? _fieldMatchPipelineIdx.value_or(0) +
                (_sharedState->resolvedPipeline.size() - originalSize)
            : viewPipeline.size();
    }

    // Update the expression context with any new namespaces the resolved pipeline has
    // introduced.
    LiteParsedPipeline liteParsedPipeline(resolvedNs, viewPipeline);
    _fromExpCtx = makeCopyFromExpressionContext(
        _fromExpCtx,
        resolvedNs,
        boost::none,
        boost::none,
        ResolvedNamespace::makeForView(_fromNs, resolvedNs, viewPipeline));

    // TODO SERVER-122035 Remove this workaround once viewless timeseries collections become the
    // default after 9.0 branching.
    // When a $lookup resolves a sharded timeseries view, the ResolvedView may arrive with
    // timeseriesUsesExtendedRange=false because the view was resolved on a different shard
    // (e.g. after movePrimary relocated system.views) that never received extended-range
    // inserts and therefore has the per-node in-memory flag unset. Check the local buckets
    // collection, which has the authoritative flag if this shard owns the data.
    if (resolvedNs.isTimeseriesBucketsCollection() &&
        !_fromExpCtx->getRequiresTimeseriesExtendedRangeSupport()) {
        auto catalog = CollectionCatalog::get(_fromExpCtx->getOperationContext());
        auto bucketsPtr = catalog->establishConsistentCollection(
            _fromExpCtx->getOperationContext(), resolvedNs, boost::none);
        if (bucketsPtr && bucketsPtr->getRequiresTimeseriesExtendedRangeSupport()) {
            _fromExpCtx->setRequiresTimeseriesExtendedRangeSupport(true);
        }
    }

    _fromExpCtx->addResolvedNamespaces(liteParsedPipeline.getInvolvedNamespaces());
    _fromExpCtx->addResolvedNamespaces({resolvedNs});

    // Parse the new pipeline and prepare it again. We must resolve the view before entering
    // 'finalizeAndMaybePreparePipelineForExecution', since that function requires accessing
    // collection catalog data.
    pipeline_factory::MakePipelineOptions pipelineOpts = pipeline_factory::kDesugarOnly;
    pipelineOpts.validator = mongo::lookupPipeValidator;
    std::unique_ptr<mongo::Pipeline> parsedPipeline = mongo::pipeline_factory::makePipeline(
        _sharedState->resolvedPipeline, _fromExpCtx, pipelineOpts);

    return pExpCtx->getMongoProcessInterface()->finalizeAndMaybePreparePipelineForExecution(
        _fromExpCtx,
        std::move(parsedPipeline),
        attachCursorAfterOptimizing,
        optimizePipeline,
        shardTargetingPolicy);
}

void LookUpStage::prepareStateToBuildPipeline(
    const boost::intrusive_ptr<ExpressionContext>& fromExpCtx, const Document& inputDoc) {
    if (hasLocalFieldForeignFieldJoin()) {
        auto matchStage = DocumentSourceLookUp::makeMatchStageFromInput(
            inputDoc, *_localField, _foreignField->fullPath(), _additionalFilter);
        // We've already allocated space for the trailing $match stage in
        // '_sharedState->resolvedPipeline'.
        _sharedState->resolvedPipeline[*_fieldMatchPipelineIdx] = matchStage;
    }

    // Copy all 'let' variables into the foreign pipeline's expression context.
    _variables.copyToExpCtx(_variablesParseState, fromExpCtx.get());
    fromExpCtx->setPlanCache(ExpressionContext::PlanCacheOptions::kForcePlanCache);

    // Resolve the 'let' variables to values per the given input document.
    resolveLetVariables(inputDoc, &fromExpCtx->variables);

    if (!foreignShardedLookupAllowed() && !fromExpCtx->getInRouter()) {
        // Enforce that the foreign collection must be unsharded for lookup.
        fromExpCtx->getMongoProcessInterface()->expectUntrackedCollectionInScope(
            fromExpCtx->getOperationContext(), fromExpCtx->getNamespaceString(), boost::none);
    }
}

std::unique_ptr<mongo::Pipeline> LookUpStage::buildStreamsPipeline(
    const boost::intrusive_ptr<ExpressionContext>& fromExpCtx, const Document& inputDoc) {
    prepareStateToBuildPipeline(fromExpCtx, inputDoc);

    pipeline_factory::MakePipelineOptions pipelineOpts;
    pipelineOpts.alreadyOptimized = false;
    pipelineOpts.optimize = true;
    pipelineOpts.validator = mongo::lookupPipeValidator;
    // The streams engine attaches its own remote cursor source, so we don't need to do it here.
    pipelineOpts.attachCursorSource = false;
    // The streams engine does not care about sharding, and so it does not allow shard targeting.
    pipelineOpts.shardTargetingPolicy = ShardTargetingPolicy::kNotAllowed;

    return pipeline_factory::makePipeline(_sharedState->resolvedPipeline, fromExpCtx, pipelineOpts);
}

std::unique_ptr<mongo::Pipeline> LookUpStage::buildPipeline(
    const boost::intrusive_ptr<ExpressionContext>& fromExpCtx, const Document& inputDoc) {
    prepareStateToBuildPipeline(fromExpCtx, inputDoc);

    // Avoid adding the cache optimization if optimizations are disabled.
    if (auto fp = globalFailPointRegistry().find("disablePipelineOptimization");
        fp && fp->shouldFail() && _cache) {
        _cache->abandon();
    }

    // By default, $lookup does not support sharded 'from' collections.
    const ShardTargetingPolicy shardTargetingPolicy = foreignShardedLookupAllowed()
        ? ShardTargetingPolicy::kAllowed
        : ShardTargetingPolicy::kNotAllowed;

    pipeline_factory::MakePipelineOptions pipelineOpts = pipeline_factory::kDesugarOnly;
    pipelineOpts.validator = mongo::lookupPipeValidator;
    if (_fromNsIsAView) {
        pipelineOpts.resolveInvolvedNamespacesFn =
            makeLookupViewBinder(fromExpCtx,
                                 _fromNs,
                                 _sharedState->viewBindingStart,
                                 _sharedState->resolvedPipelineViewBinding ==
                                         LookupResolvedPipelineViewBinding::kAlreadyBound
                                     ? PipelineResolver::ViewApplication::kMaterialized
                                     : PipelineResolver::ViewApplication::kBindByReference);
    }

    std::unique_ptr<mongo::Pipeline> parsedPipeline = mongo::pipeline_factory::makePipeline(
        _sharedState->resolvedPipeline, fromExpCtx, pipelineOpts);

    // If we don't have a cache, optimize and translate, and attach a cursor to the pipeline
    // immediately.
    if (!_cache || _cache->isAbandoned()) {
        try {
            return pExpCtx->getMongoProcessInterface()->finalizeAndMaybePreparePipelineForExecution(
                fromExpCtx,
                std::move(parsedPipeline),
                /*attachCursorAfterOptimizing=*/true,
                pipeline_optimization::optimizeAndValidatePipeline,
                shardTargetingPolicy);
        } catch (const ExceptionFor<ErrorCodes::CommandOnShardedViewNotSupportedOnMongod>& e) {
            // This exception returns the information we need to resolve a sharded view. Update the
            // pipeline with the resolved view definition.
            return buildPipelineFromViewDefinition(
                fromExpCtx,
                e->getResolvedNamespace(),
                isRawDataOperation(pExpCtx->getOperationContext()) && e->isTimeseries()
                    ? std::vector<BSONObj>{}
                    : e->getBsonPipeline(),
                /*attachCursorAfterOptimizing=*/true,
                shardTargetingPolicy,
                pipeline_optimization::optimizeAndValidatePipeline);
        }
    }

    std::unique_ptr<mongo::Pipeline> pipeline;
    // If the subpipeline is reading documents from the cache, we should not attach a cursor.
    bool cacheIsServing = _cache->isServing();

    const auto& optimizePipeline = [this](mongo::Pipeline* pipeline) {
        tassert(11028105, "Expected pipeline to optimize", pipeline);
        // We've already validated above the cache exists and is not abandoned, so we should
        // always apply the optimization here.
        addCacheStageAndOptimize(DocumentSourceSequentialDocumentCache::create(_fromExpCtx, _cache),
                                 *pipeline);

        // We perform pipeline validation again after adding the cache stage, given that stages with
        // a stage constraint of PositionRequirement::kCustom will only perform validation checks
        // when 'alreadyOptimized' is true. If we avoid this check we could potentially try to
        // execute invalid pipelines.
        pipeline->validateCommon(/*alreadyOptimized=*/true);
    };

    try {
        pipeline = pExpCtx->getMongoProcessInterface()->finalizeAndMaybePreparePipelineForExecution(
            fromExpCtx,
            std::move(parsedPipeline),
            !cacheIsServing,
            optimizePipeline,
            shardTargetingPolicy);
    } catch (const ExceptionFor<ErrorCodes::CommandOnShardedViewNotSupportedOnMongod>& e) {
        // This exception returns the information we need to resolve a sharded view. Update the
        // pipeline with the resolved view definition and retry to attach the cursor.
        pipeline = buildPipelineFromViewDefinition(
            fromExpCtx,
            e->getResolvedNamespace(),
            isRawDataOperation(pExpCtx->getOperationContext()) && e->isTimeseries()
                ? std::vector<BSONObj>{}
                : e->getBsonPipeline(),
            !cacheIsServing,
            shardTargetingPolicy,
            optimizePipeline);
    }

    // If the cache has been abandoned, release it.
    if (_cache->isAbandoned()) {
        _cache.reset();
    }

    invariant(pipeline);
    return pipeline;
}

GetNextResult LookUpStage::unwindResult() {

    // Loop until we get a document that has at least one match.
    // Note we may return early from this loop if our source stage is exhausted or if the unwind
    // source was asked to return empty arrays and we get a document without a match.
    while (!_nextValue) {
        // Accumulate stats from the pipeline for the previous input, if applicable. This is to
        // avoid missing the accumulation of stats on an early exit (below) if the input (i.e., left
        // side of the lookup) is done.
        if (_sharedState->execPipeline) {
            _sharedState->execPipeline->accumulatePlanSummaryStats(_stats.planSummaryStats);
            _sharedState->execPipeline->reattachToOperationContext(pExpCtx->getOperationContext());
            _sharedState->execPipeline->dispose();
            _sharedState->execPipeline.reset();
            _sharedState->pipeline.reset();
        }

        auto nextInput = pSource->getNext();
        if (!nextInput.isAdvanced()) {
            return nextInput;
        }

        _input = nextInput.releaseDocument();

        boost::optional<Value> resultCacheKey = _resultCache.computeKey(*_input, _localField);
        if (const Value* cached = resultCacheKey ? _resultCache.get(*resultCacheKey) : nullptr) {
            _cachedUnwindResults = *cached;
            _cachedUnwindResultsPos = 0;
        } else {
            _sharedState->pipeline = buildPipeline(_fromExpCtx, *_input);

            // The $lookup stage takes responsibility for disposing of its Pipeline, since it will
            // potentially be used by multiple OperationContexts, and the $lookup stage is part of
            // an outer Pipeline that will propagate dispose() calls before being destroyed.
            _sharedState->execPipeline = exec::agg::buildPipeline(_sharedState->pipeline->freeze());

            // Started only after buildPipeline(), which disables the cache if it finds the
            // foreign namespace is a view.
            if (resultCacheKey) {
                _pendingResultCacheEntry = _resultCache.beginPut(*resultCacheKey);
            }
        }

        _cursorIndex = 0;
        _nextValue = nextUnwindForeignResult();

        if (_unwindPreserveNullsAndEmptyArrays && !_nextValue) {
            // There were no results for this cursor, but the $unwind was asked to preserve empty
            // arrays, so we should return a document without the array.
            MutableDocument output(std::move(*_input));
            // Note this will correctly create objects in the prefix of '_as', to act as if we had
            // created an empty array and then removed it.
            output.setNestedField(_as, Value());
            if (_unwindIndexPathField) {
                output.setNestedField(*_unwindIndexPathField, Value(BSONNULL));
            }
            return output.freeze();
        }
    }

    invariant(bool(_input) && bool(_nextValue));
    auto currentValue = *_nextValue;
    _nextValue = nextUnwindForeignResult();

    // Move input document into output if this is the last or only result, otherwise perform a copy.
    MutableDocument output(_nextValue ? *_input : std::move(*_input));
    output.setNestedField(_as, Value(currentValue));

    if (_unwindIndexPathField) {
        output.setNestedField(*_unwindIndexPathField, Value(_cursorIndex));
    }

    ++_cursorIndex;
    return output.freeze();
}

boost::optional<Document> LookUpStage::nextUnwindForeignResult() {
    // We may be in the process of unwinding cached results.
    if (_cachedUnwindResults) {
        const auto& results = _cachedUnwindResults->getArray();
        if (_cachedUnwindResultsPos < results.size()) {
            const auto& next = results[_cachedUnwindResultsPos];
            ++_cachedUnwindResultsPos;
            return next.getDocument();
        }
        _cachedUnwindResults.reset();
        return boost::none;
    }

    // Otherwise, get the next result, and add it to the cache entry if we're building
    // one. If it's the end of the pipeline, place the completed cache entry in the
    // map.
    // If we're not building a cache entry, just return the result.
    auto next = _sharedState->execPipeline->getNext();
    if (_pendingResultCacheEntry) {
        if (next) {
            _pendingResultCacheEntry->append(*next);
        } else {
            _resultCache.finishPut(std::move(*_pendingResultCacheEntry));
            _pendingResultCacheEntry.reset();
        }
    }
    return next;
}

bool LookUpStage::foreignShardedLookupAllowed() const {
    const auto fcvSnapshot = serverGlobalParams.mutableFCV.acquireFCVSnapshot();
    return !pExpCtx->getOperationContext()->inMultiDocumentTransaction() ||
        gFeatureFlagAllowAdditionalParticipants.isEnabled(fcvSnapshot);
}

void LookUpStage::resolveLetVariables(const Document& localDoc, Variables* variables) {
    invariant(variables);

    for (auto& letVar : _letVariables) {
        auto value = letVar.expression->evaluate(localDoc, &pExpCtx->variables, _expressionEvalCtx);
        variables->setConstantValue(letVar.id, value);
    }
}

void LookUpStage::reInitializeCache_forTest(size_t maxCacheSizeBytes) {
    invariant(!hasLocalFieldForeignFieldJoin());
    invariant(!_cache || (_cache->isBuilding() && _cache->sizeBytes() == 0));
    _cache = std::make_shared<SequentialDocumentCache>(maxCacheSizeBytes);
}

}  // namespace exec::agg
}  // namespace mongo
