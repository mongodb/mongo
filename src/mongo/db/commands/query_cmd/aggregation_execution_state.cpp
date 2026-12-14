// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/commands/query_cmd/aggregation_execution_state.h"

#include "mongo/db/commands/server_status/server_status_metric.h"
#include "mongo/db/exec/disk_use_options_gen.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/pipeline/expression_context_builder.h"
#include "mongo/db/pipeline/owned_lite_parsed_pipeline.h"
#include "mongo/db/pipeline/resolved_namespace.h"
#include "mongo/db/pipeline/search/search_helper.h"
#include "mongo/db/profile_settings.h"
#include "mongo/db/query/collation/collator_factory_interface.h"
#include "mongo/db/query/collection_query_info.h"
#include "mongo/db/query/multiple_collection_accessor.h"
#include "mongo/db/query/query_feature_flags_gen.h"
#include "mongo/db/query/query_request_helper.h"
#include "mongo/db/query/query_settings/query_settings_service.h"
#include "mongo/db/shard_role/initialize_auto_get_helper.h"
#include "mongo/db/shard_role/shard_catalog/collection.h"
#include "mongo/db/shard_role/shard_catalog/collection_uuid_mismatch.h"
#include "mongo/db/shard_role/shard_catalog/operation_sharding_state.h"
#include "mongo/db/shard_role/shard_catalog/raw_data_operation.h"
#include "mongo/db/storage/storage_options.h"
#include "mongo/db/timeseries/timeseries_request_util.h"
#include "mongo/db/topology/sharding_state.h"
#include "mongo/db/version_context.h"
#include "mongo/db/views/pipeline_resolver.h"
#include "mongo/db/views/view_catalog_helpers.h"

#include <fmt/format.h>

namespace mongo {
namespace {

MONGO_FAIL_POINT_DEFINE(hangAfterAcquiringCollectionCatalog);

Counter64& timeseriesViewKickbackRetryCount =
    *MetricBuilder<Counter64>("query.extensionsInsideHybridSearch.timeseriesViewKickbackRetries");

/**
 * This class represents catalog state for normal (i.e., not change stream or collectionless)
 * pipelines.
 *
 * The catalog resources are managed in the RAII style, being acquired in the constructor and
 * relinquished in the destructor (unless relinquished early by calling 'relinquishResources()').
 */
class DefaultAggCatalogState : public AggCatalogState {
public:
    DefaultAggCatalogState(const DefaultAggCatalogState&) = delete;
    DefaultAggCatalogState(DefaultAggCatalogState&&) = delete;

    explicit DefaultAggCatalogState(const AggExState& aggExState)
        : AggCatalogState{aggExState},
          _secondaryExecNssList{aggExState.getForeignExecutionNamespaces()} {
        initContext(AcquisitionPrerequisites::ViewMode::kCanBeView);
        if (_collections.hasMainCollection()) {
            _uuid = _collections.getMainCollection()->uuid();
        }
    }

    bool lockAcquired() const override {
        return _mainAcq.has_value();
    }

    std::pair<std::unique_ptr<CollatorInterface>, ExpressionContextCollationMatchesDefault>
    resolveCollator() const override {
        return ::mongo::resolveCollator(
            _aggExState.getOpCtx(),
            _aggExState.getRequest().getCollation().get_value_or(BSONObj()),
            _collections.getMainCollection());
    }

    const CollectionOrViewAcquisition& getMainCollectionOrView() const override {
        tassert(10240801, "Expected resources to be acquired", lockAcquired());
        return *_mainAcq;
    }

    query_shape::CollectionType getMainCollectionType() const override {
        tassert(10240802, "Expected resources to be acquired", lockAcquired());
        return _mainAcq->getCollectionType();
    }

    void getStatsTrackerIfNeeded(boost::optional<AutoStatsTracker>& statsTracker) const override {
        // By default '_mainAcq' will create a stats tracker, so no need to need to instantiate an
        // AutoStatsTracker here.
    }

    const MultipleCollectionAccessor& getCollections() const override {
        return _collections;
    }

    std::shared_ptr<const CollectionCatalog> getCatalog() const override {
        return _catalog;
    }

    StatusWith<ResolvedNamespace> resolveView(
        OperationContext* opCtx,
        const NamespaceString& nss,
        boost::optional<BSONObj> timeSeriesCollator) const override {
        return view_catalog_helpers::resolveView(opCtx, _catalog, nss, timeSeriesCollator);
    }

    StatusWith<ResolvedNamespaceMap> resolveInvolvedNamespaces(
        OperationContext* opCtx) const override {
        auto pipelineInvolvedNamespaces = _aggExState.getInvolvedNamespaces();

        // If there are no involved namespaces, return before attempting to take any locks.
        if (pipelineInvolvedNamespaces.empty()) {
            return {ResolvedNamespaceMap()};
        }

        ResolvedNamespaceMap resolvedNamespaces;
        for (const auto& [nss, rn] : _aggExState.getPreResolvedForeignViews()) {
            resolvedNamespaces.insert_or_assign(nss, rn);
        }
        std::deque<NamespaceString> namespaces(pipelineInvolvedNamespaces.begin(),
                                               pipelineInvolvedNamespaces.end());
        auto status = extendResolvedNamespaces(opCtx, std::move(namespaces), resolvedNamespaces);
        if (!status.isOK()) {
            return status;
        }
        return resolvedNamespaces;
    }

    Status extendResolvedNamespaces(OperationContext* opCtx,
                                    std::deque<NamespaceString> involvedNamespacesQueue,
                                    ResolvedNamespaceMap& resolvedNamespaces) const override {
        while (!involvedNamespacesQueue.empty()) {
            NamespaceString involvedNs = std::move(involvedNamespacesQueue.front());
            involvedNamespacesQueue.pop_front();
            if (resolvedNamespaces.find(involvedNs) != resolvedNamespaces.end()) {
                continue;
            }

            // If 'ns' refers to a view namespace, then we resolve its definition.
            auto resolveViewDefinition = [&](const NamespaceString& ns) -> Status {
                auto resolvedView =
                    view_catalog_helpers::resolveView(opCtx, _catalog, ns, boost::none);
                if (!resolvedView.isOK()) {
                    return resolvedView.getStatus().withContext(
                        str::stream()
                        << "Failed to resolve view '" << involvedNs.toStringForErrorMsg());
                }

                // The mongos all-view resolution path doesn't correctly handle timeseries views. We
                // still need to handle timeseries views in 9.0 because of FCV downgrades. We
                // perform a kickback here to retry the aggregation without hybrid search enabled to
                // ensure we handle the view correctly.
                const auto& ifrContext = getIfrContext();
                const bool extensionsInsideHybridSearchEnabled = ifrContext &&
                    ifrContext->getSavedFlagValue(
                        feature_flags::gFeatureFlagExtensionsInsideHybridSearch);
                search_helpers::throwIfrKickbackIfNecessary(
                    extensionsInsideHybridSearchEnabled && resolvedView.getValue().isTimeseries(),
                    feature_flags::gFeatureFlagExtensionsInsideHybridSearch,
                    timeseriesViewKickbackRetryCount,
                    "Aggregations involving timeseries views are not yet supported under "
                    "featureFlagExtensionsInsideHybridSearch. Retrying with the flag disabled.");

                auto&& underlyingNs = resolvedView.getValue().getResolvedNamespace();
                // Attempt to acquire UUID of the underlying collection using lock free method.
                boost::optional<UUID> uuid = _catalog->lookupUUIDByNSS(opCtx, underlyingNs);
                ResolvedNamespaceViewOptions viewOpts;
                viewOpts.involvedNamespaceIsAView = true;
                viewOpts.shouldParseLpp = true;
                viewOpts.collUUID = uuid;
                viewOpts.options = std::make_shared<LiteParserOptions>(
                    LiteParserOptions{.ifrContext = getIfrContext()});
                resolvedNamespaces[ns] =
                    ResolvedNamespace(ns,
                                      underlyingNs,
                                      resolvedView.getValue().getBsonPipeline(),
                                      resolvedView.getValue().getDefaultCollation(),
                                      std::move(viewOpts));

                // We parse the pipeline corresponding to the resolved view in case we must
                // resolve other view namespaces that are also involved.
                LiteParserOptions resolvedViewLpOpts{.ifrContext = getIfrContext()};
                LiteParsedPipeline resolvedViewLitePipeline(
                    resolvedView.getValue().getResolvedNamespace(),
                    resolvedView.getValue().getBsonPipeline(),
                    /*isRunningAgainstView_ForHybridSearch=*/false,
                    resolvedViewLpOpts);

                const auto& resolvedViewInvolvedNamespaces =
                    resolvedViewLitePipeline.getInvolvedNamespaces();
                involvedNamespacesQueue.insert(involvedNamespacesQueue.end(),
                                               resolvedViewInvolvedNamespaces.begin(),
                                               resolvedViewInvolvedNamespaces.end());
                return Status::OK();
            };

            // We must look up collection using the catalog acquired above with the same storage
            // snapshot that the acquisitions above used.
            boost::optional<Timestamp> readTimestamp =
                shard_role_details::getRecoveryUnit(_aggExState.getOpCtx())
                    ->getPointInTimeReadTimestamp();
            CollectionPtr collPtr = CollectionPtr(_catalog->establishConsistentCollection(
                _aggExState.getOpCtx(), NamespaceStringOrUUID(involvedNs), readTimestamp));

            if (collPtr) {
                resolvedNamespaces[involvedNs] = {
                    involvedNs, std::vector<BSONObj>{}, collPtr->uuid()};
            } else if (_catalog->lookupView(opCtx, involvedNs)) {
                auto status = resolveViewDefinition(involvedNs);
                if (!status.isOK()) {
                    return status;
                }
            } else {
                // 'involvedNs' is neither a view nor a collection, so resolve it as an empty
                // pipeline to treat it as reading from a non-existent collection.
                resolvedNamespaces[involvedNs] = {involvedNs, std::vector<BSONObj>{}};
            }
        }

        // Now that all transitively-involved namespaces are in the map, walk each view entry's
        // parsed pipeline and recursively resolve any subpipeline-target views in place. After
        // this loop, every view entry's '_parsedPipeline' has its nested view references
        // already stitched in, so a downstream consumer that clones it via
        // ResolvedNamespace::getViewPipeline() gets a fully-resolved pipeline rather than one that
        // still
        // refers to other map entries by namespace.
        //
        // The 'mainNss' passed to the recursive resolver is each entry's BACKING namespace, not the
        // view's own key. Backing namespaces are never view entries, so the
        // top-level binding branch in resolveInvolvedNamespacesOnLiteParsedPipeline is skipped — we
        // don't apply this view to itself, we only recurse into its subpipelines.
        for (auto& [_, entry] : resolvedNamespaces) {
            if (entry.getMutableParsedPipeline()) {
                // Desugar the view's lite-parsed pipeline before resolving its subpipeline views.
                // TODO SERVER-131677: combine desugaring and resolveInvolvedNamespaces into a
                // single API so callers cannot resolve a non-desugared pipeline by mistake.
                if (!entry.getLiteParserOptions()) {
                    entry.setLiteParserOptions(std::make_shared<LiteParserOptions>(
                        LiteParserOptions{.ifrContext = getIfrContext()}));
                }
                entry.desugarViewPipeline();
                PipelineResolver::resolveInvolvedNamespacesOnLiteParsedPipeline(
                    &entry.getMutableParsedPipeline()->pipeline(),
                    entry.getResolvedNamespace(),
                    resolvedNamespaces);
            }
        }

        return Status::OK();
    }

    boost::optional<UUID> getUUID() const override {
        return _uuid;
    }

    /**
     * Returns true if the collection is a viewful or viewless timeseries collection.
     */
    bool isTimeseries() const override {
        if (!lockAcquired()) {
            return false;
        }

        // If the collection is timeseries, enabling 'rawData' will treat the aggregation as
        // happening directly on the underlying bucket formatted documents, without any timeseries
        // translation, and is thus not considered a timeseries query. If the collection is not
        // timeseries, we would return false anyway.
        if (isRawDataOperation(_aggExState.getOpCtx())) {
            return false;
        }

        if (_mainAcq->isView() && _mainAcq->getView().getViewDefinition().timeseries()) {
            return true;
        }
        if (_mainAcq->collectionExists() &&
            _mainAcq->getCollectionPtr()->isTimeseriesCollection()) {
            return true;
        }
        return false;
    }

    void relinquishResources() override {
        _mainAcq.reset();
        _collections.clear();
    }

    void stashResources(TransactionResourcesStasher* transactionResourcesStasher) override {
        tassert(10096103,
                "DefaultAggCatalogStateWithAcquisition::stashResources got null stasher",
                transactionResourcesStasher);

        // First release our own CollectionAcquisitions references.
        relinquishResources();

        // Stash the remaining ShardRole::TransactionResources that back the CollectionAcquisitions
        // currently held by the query plan executor.
        stashTransactionResourcesFromOperationContext(_aggExState.getOpCtx(),
                                                      transactionResourcesStasher);
    }

private:
    /**
     * This is the method that does the actual acquisition and initialization of catalog data
     * structures, during construction of subclass instances.
     */
    void initContext(const AcquisitionPrerequisites::ViewMode& viewMode) {
        auto opCtx = _aggExState.getOpCtx();
        auto executionNss = _aggExState.getExecutionNss();

        AutoStatsTracker statsTracker(
            opCtx,
            executionNss,
            Top::LockType::ReadLocked,
            AutoStatsTracker::LogMode::kUpdateTopAndCurOp,
            DatabaseProfileSettings::get(_aggExState.getOpCtx()->getServiceContext())
                .getDatabaseProfileLevel(_aggExState.getExecutionNss().dbName()),
            Date_t::max(),
            _secondaryExecNssList.begin(),
            _secondaryExecNssList.end());

        CollectionOrViewAcquisitionMap secondaryAcquisitions;
        secondaryAcquisitions.reserve(_secondaryExecNssList.size() + 1);
        auto initAutoGetCallback = [&]() {
            CollectionOrViewAcquisitionRequests acquisitionRequests;
            acquisitionRequests.reserve(_secondaryExecNssList.size() + 1);

            // Emplace the main acquisition request.
            acquisitionRequests.emplace_back(CollectionOrViewAcquisitionRequest::fromOpCtx(
                opCtx, executionNss, AcquisitionPrerequisites::kRead, viewMode));

            // Emplace a request for every secondary nss.
            for (auto& nss : _secondaryExecNssList) {
                auto r = CollectionOrViewAcquisitionRequest::fromOpCtx(
                    opCtx, nss, AcquisitionPrerequisites::kRead, viewMode);
                acquisitionRequests.emplace_back(std::move(r));
            }

            // Acquire all the collection and extract the main acquisition
            secondaryAcquisitions = makeAcquisitionMap(
                acquireCollectionsOrViewsMaybeLockFree(opCtx, acquisitionRequests));
            _mainAcq.emplace(secondaryAcquisitions.extract(executionNss).mapped());
        };

        bool isAnySecondaryCollectionNotLocal = initializeAutoGet(_aggExState.getOpCtx(),
                                                                  _aggExState.getExecutionNss(),
                                                                  _secondaryExecNssList,
                                                                  initAutoGetCallback);

        uassertStatusOK(repl::ReplicationCoordinator::get(opCtx)->checkCanServeReadsFor(
            opCtx,
            _aggExState.getExecutionNss(),
            ReadPreferenceSetting::get(opCtx).canRunOnSecondary()));

        bool isAnySecondaryNamespaceAView =
            std::any_of(secondaryAcquisitions.begin(),
                        secondaryAcquisitions.end(),
                        [](const auto& acq) { return acq.second.isView(); });

        bool isAnySecondaryNamespaceAViewOrNotFullyLocal =
            isAnySecondaryNamespaceAView || isAnySecondaryCollectionNotLocal;

        _collections = MultipleCollectionAccessor(
            *_mainAcq, secondaryAcquisitions, isAnySecondaryNamespaceAViewOrNotFullyLocal);
        // Return the catalog that gets implicitly stashed during the collection acquisition
        // above, which also implicitly opened a storage snapshot. This catalog object can
        // be potentially different than the one obtained before and will be in sync with
        // the opened snapshot.
        _catalog = CollectionCatalog::get(_aggExState.getOpCtx());

        hangAfterAcquiringCollectionCatalog.executeIf(
            [&](const auto&) { hangAfterAcquiringCollectionCatalog.pauseWhileSet(); },
            [&](const BSONObj& data) {
                return _aggExState.getExecutionNss().coll() == data["collection"].valueStringData();
            });

        // TODO SERVER-111172: Remove this test once view-ful timeseries are removed and 9.0 is LTS.
        if (!_mainAcq->collectionExists() && executionNss.isTimeseriesBucketsCollection()) {
            // We resolved a timeseries view, but didn't later find the targeted buckets collection.
            // If we continue execution, we will return no documents.
            //
            // This can happen in multiple ways, such as:
            // 1. Because the timeseries collection is being converted to viewless timeseries.
            // 2. Due to the timeseries collection (buckets + view) being concurrently dropped.
            // 3. Due to a 'orphaned' timeseries view (e.g. because of a stepdown during a drop).
            //
            // In scenario (1), it is incorrect to return empty results. To avoid this:
            // * If the aggregation runs locally via a timeseries view, throw CollectionBecameView
            //   to re-resolve it over the now viewless timeseries collection.
            // * If the aggregation was resolved remotely (e.g. view kickback via the router),
            //   interrupt it by a retriable error, a higher level is responsible for the retry.
            //
            // In scenarios like (2) or (3), preserve the existing (v8.0) behavior of returning
            // empty results on queries over dropped or incomplete viewful timeseries collections.
            auto timeseriesMainNss = executionNss.getTimeseriesViewNamespace();
            auto readTimestamp =
                shard_role_details::getRecoveryUnit(opCtx)->getPointInTimeReadTimestamp();
            auto coll = CollectionCatalog::get(opCtx)->establishConsistentCollection(
                opCtx, timeseriesMainNss, readTimestamp);
            if (coll && coll->isTimeseriesCollection()) {
                if (_aggExState.isView()) {
                    uasserted(
                        ErrorCodes::CollectionBecameView,
                        "Timeseries collection upgraded to viewless format while resolving view");
                }

                uasserted(ErrorCodes::InterruptedDueToTimeseriesUpgradeDowngrade,
                          fmt::format(
                              "Operation on collection '{}' was interrupted due to a time-series "
                              "metadata change during aggregation resolution. Retry the operation.",
                              executionNss.toStringForErrorMsg()));
            }
        }
    }


protected:
    /**
     * Constructor used by Oplog subclass.
     */
    DefaultAggCatalogState(const AggExState& aggExState,
                           const AcquisitionPrerequisites::ViewMode& viewMode)
        : AggCatalogState{aggExState} {
        initContext(viewMode);
    }

    const std::vector<NamespaceStringOrUUID> _secondaryExecNssList;

    // If the namespace is a view, the lock will be released before re-running the expanded
    // aggregation.
    boost::optional<CollectionOrViewAcquisition> _mainAcq;
    MultipleCollectionAccessor _collections;
    std::shared_ptr<const CollectionCatalog> _catalog;
    boost::optional<UUID> _uuid;
};

/**
 * Change stream pipelines have some subtle differences from normal pipelines. This class
 * encapsulates them.
 */
class OplogAggCatalogState : public DefaultAggCatalogState {
public:
    explicit OplogAggCatalogState(const AggExState& aggExState)
        : DefaultAggCatalogState{aggExState,
                                 AcquisitionPrerequisites::ViewMode::kMustBeCollection} {}

    void validate() const override {
        AggCatalogState::validate();

        // Raise an error if original nss is a view or timeseries collection. We do not need to
        // check this if we are opening a stream on an entire db or across the cluster.
        if (!_aggExState.getOriginalNss().isCollectionlessAggregateNS()) {
            // Only allow change streams over timeseries collections when 'rawData' set to true.
            // This will result in change streams emitting events in the internal bucket format.
            if (!isRawDataOperation(_aggExState.getOpCtx())) {
                uassert(ErrorCodes::CommandNotSupported,
                        fmt::format("Cannot run aggregation on timeseries with namespace {}",
                                    _aggExState.getOriginalNss().toStringForErrorMsg()),
                        !isTimeseries());
            }
            uassert(ErrorCodes::CommandNotSupportedOnView,
                    str::stream() << "Namespace "
                                  << _aggExState.getOriginalNss().toStringForErrorMsg()
                                  << " is a view, not a collection",
                    !_catalog->lookupView(_aggExState.getOpCtx(), _aggExState.getOriginalNss()));
        }
    }

    /**
     * Returns true if the collection is a timeseries collection (backed by view or viewless).
     */
    bool isTimeseries() const override {
        if (auto collPtr = _catalog->lookupCollectionByNamespace(_aggExState.getOpCtx(),
                                                                 _aggExState.getOriginalNss())) {
            return collPtr->isTimeseriesCollection();
        }
        return false;
    }

    std::pair<std::unique_ptr<CollatorInterface>, ExpressionContextCollationMatchesDefault>
    resolveCollator() const override {
        // If the user specified an explicit collation, adopt it; otherwise, use the simple
        // collation. We do not inherit the collection's default collation or UUID, since the
        // stream may be resuming from a point before the current UUID existed.
        return ::mongo::resolveCollator(
            _aggExState.getOpCtx(),
            _aggExState.getRequest().getCollation().get_value_or(BSONObj()),
            CollectionPtr{});
    }

    ~OplogAggCatalogState() override {}
};


/**
 * AggCatalogState subclass for pipelines that do not access any collections. They do not have a
 * main collection and they do not access other collections (e.g., via $lookup).
 */
class CollectionlessAggCatalogState : public AggCatalogState {
public:
    explicit CollectionlessAggCatalogState(const AggExState& aggExState)
        : AggCatalogState{aggExState}, _catalog(CollectionCatalog::latest(aggExState.getOpCtx())) {}

    bool lockAcquired() const override {
        // Collectionless pipelines never acquire catalog locks, and thus never contain a valid
        // catalog context.
        return false;
    }

    void getStatsTrackerIfNeeded(boost::optional<AutoStatsTracker>& tracker) const override {
        // If this is a collectionless aggregation, we won't create '_ctx' but will still need
        // an AutoStatsTracker to record CurOp and Top entries.
        tracker.emplace(_aggExState.getOpCtx(),
                        _aggExState.getExecutionNss(),
                        Top::LockType::NotLocked,
                        AutoStatsTracker::LogMode::kUpdateTopAndCurOp,
                        DatabaseProfileSettings::get(_aggExState.getOpCtx()->getServiceContext())
                            .getDatabaseProfileLevel(_aggExState.getExecutionNss().dbName()));
    }

    std::pair<std::unique_ptr<CollatorInterface>, ExpressionContextCollationMatchesDefault>
    resolveCollator() const override {
        return ::mongo::resolveCollator(
            _aggExState.getOpCtx(),
            _aggExState.getRequest().getCollation().get_value_or(BSONObj()),
            CollectionPtr());
    }

    const CollectionOrViewAcquisition& getMainCollectionOrView() const override {
        MONGO_UNREACHABLE;
    }

    bool isCollectionlessAggregation() const override {
        return true;
    }

    query_shape::CollectionType getMainCollectionType() const override {
        MONGO_UNREACHABLE;
    }

    const MultipleCollectionAccessor& getCollections() const override {
        return _emptyMultipleCollectionAccessor;
    }

    std::shared_ptr<const CollectionCatalog> getCatalog() const override {
        return _catalog;
    }

    StatusWith<ResolvedNamespace> resolveView(
        OperationContext* opCtx,
        const NamespaceString& nss,
        boost::optional<BSONObj> timeSeriesCollator) const override {
        return view_catalog_helpers::resolveView(opCtx, _catalog, nss, timeSeriesCollator);
    }

    StatusWith<ResolvedNamespaceMap> resolveInvolvedNamespaces(
        OperationContext* opCtx) const override {
        return {ResolvedNamespaceMap()};
    }

    Status extendResolvedNamespaces(OperationContext* opCtx,
                                    std::deque<NamespaceString> namespaces,
                                    ResolvedNamespaceMap& resolvedNamespaces) const override {
        return Status::OK();
    }

    boost::optional<UUID> getUUID() const override {
        return boost::none;
    }

    bool isTimeseries() const final {
        return false;
    }

    void relinquishResources() override {}

    void stashResources(TransactionResourcesStasher* transactionResourcesStasher) override {}

    ~CollectionlessAggCatalogState() override {}

private:
    static const MultipleCollectionAccessor _emptyMultipleCollectionAccessor;

    std::shared_ptr<const CollectionCatalog> _catalog;
};

const MultipleCollectionAccessor CollectionlessAggCatalogState::_emptyMultipleCollectionAccessor{};

}  // namespace

void AggExState::performValidationChecks() const {
    auto request = getRequest();
    auto& liteParsedPipeline = _aggReqDerivatives->liteParsedPipeline;

    liteParsedPipeline.validate(_opCtx);
    aggregation_request_helper::validateRequestWithClient(_opCtx, request);
    aggregation_request_helper::validateRequestFromClusterQueryWithoutShardKey(request);

    // If we are in a transaction, check whether the parsed pipeline supports being in
    // a transaction and if the transaction's read concern is supported.
    bool isExplain = request.getExplain().get_value_or(false);
    if (_opCtx->inMultiDocumentTransaction()) {
        liteParsedPipeline.assertSupportsMultiDocumentTransaction(isExplain);
        liteParsedPipeline.assertSupportsReadConcern(_opCtx, isExplain);
    }
}

bool AggExState::canReadUnderlyingCollectionLocally(const CollectionRoutingInfo& cri) const {
    const auto myShardId = ShardingState::get(_opCtx)->shardId();
    const auto atClusterTime = repl::ReadConcernArgs::get(_opCtx).getArgsAtClusterTime();

    auto isNssLocalFunc = [&](const auto& cm) {
        if (cm.isSharded()) {
            return false;
        } else if (cm.isUnsplittable()) {
            return cm.getMinKeyShardIdWithSimpleCollation() == myShardId;
        } else {
            return cri.getDbPrimaryShardId() == myShardId;
        }
    };

    bool isNssLocal;
    if (atClusterTime) {
        auto pitChunkManager =
            PointInTimeChunkManager::make(cri.getChunkManager(), atClusterTime->asTimestamp());
        isNssLocal = isNssLocalFunc(pitChunkManager);
    } else {
        isNssLocal = isNssLocalFunc(cri.getChunkManager());
    }

    return isNssLocal;
}

Status AggExState::collatorCompatibleWithPipeline(const CollatorInterface* collator) const {
    const auto pipelineInvolvedNamespaces = getInvolvedNamespaces();
    if (pipelineInvolvedNamespaces.empty()) {
        return Status::OK();
    }

    auto catalog = CollectionCatalog::get(_opCtx);
    for (const auto& potentialViewNs : pipelineInvolvedNamespaces) {
        if (catalog->lookupCollectionByNamespace(_opCtx, potentialViewNs)) {
            continue;
        }

        auto view = catalog->lookupView(_opCtx, potentialViewNs);
        if (!view) {
            continue;
        }
        if (!CollatorInterface::collatorsMatch(view->defaultCollator(), collator)) {
            return {ErrorCodes::OptionNotSupportedOnView,
                    str::stream() << "Cannot override a view's default collation"
                                  << potentialViewNs.toStringForErrorMsg()};
        }
    }
    return Status::OK();
}

void AggExState::adjustChangeStreamReadConcern() {
    repl::ReadConcernArgs& readConcernArgs = repl::ReadConcernArgs::get(_opCtx);
    // There is already a non-default read concern level set. Do nothing.
    if (readConcernArgs.hasLevel() && !readConcernArgs.getProvenance().isImplicitDefault()) {
        return;
    }
    // We upconvert an empty read concern to 'majority'.
    {
        // We must obtain the client lock to set the ReadConcernArgs on the operation
        // context as it may be concurrently read by CurrentOp.
        std::lock_guard<Client> lk(*_opCtx->getClient());
        readConcernArgs = repl::ReadConcernArgs(repl::ReadConcernLevel::kMajorityReadConcern);
    }

    // Wait for read concern again since we changed the original read concern.
    uassertStatusOK(waitForReadConcern(_opCtx, readConcernArgs, DatabaseName(), true));
    setPrepareConflictBehaviorForReadConcern(
        _opCtx, readConcernArgs, PrepareConflictBehavior::ignoreAndDisallowWrites);
}

std::unique_ptr<AggCatalogState> AggExState::createAggCatalogState() {
    std::unique_ptr<AggCatalogState> collectionState;
    if (hasChangeStream()) {
        // If this is a change stream, perform special checks and change the execution
        // namespace.
        uassert(4928900,
                str::stream() << AggregateCommandRequest::kCollectionUUIDFieldName
                              << " is not supported for a change stream",
                !getRequest().getCollectionUUID());

        // Replace the execution namespace with the oplog.
        setExecutionNss(NamespaceString::kRsOplogNamespace);

        // Assert that a change stream on the config server is always opened on the oplog.
        tassert(6763400,
                str::stream() << "Change stream was unexpectedly opened on the namespace: "
                              << getExecutionNss().toStringForErrorMsg() << " in the config server",
                !serverGlobalParams.clusterRole.has(ClusterRole::ConfigServer) ||
                    getExecutionNss().isOplog());

        // Upgrade and wait for read concern if necessary.
        adjustChangeStreamReadConcern();
        collectionState = AggCatalogStateFactory::createOplogAggCatalogState(*this);
    } else if (getExecutionNss().isCollectionlessAggregateNS() && getInvolvedNamespaces().empty()) {
        // We get here for aggregations that are not against a specific collection, e.g.,
        //   { aggregate: 1, pipeline: [...] }
        // that also do not access any secondary collections (via $lookup for example).
        uassert(4928901,
                str::stream() << AggregateCommandRequest::kCollectionUUIDFieldName
                              << " is not supported for a collectionless aggregation",
                !getRequest().getCollectionUUID());
        collectionState = AggCatalogStateFactory::createCollectionlessAggCatalogState(*this);
    } else {
        collectionState = AggCatalogStateFactory::createDefaultAggCatalogState(*this);

        if (isRawDataOperation(getOpCtx())) {
            auto [isTimeseriesViewRequest, translatedNs] =
                timeseries::isTimeseriesViewRequest(getOpCtx(), getRequest());
            if (isTimeseriesViewRequest) {
                setExecutionNss(translatedNs);
                collectionState->relinquishResources();
                collectionState = AggCatalogStateFactory::createDefaultAggCatalogState(*this);
            }
        }
    }

    collectionState->validate();

    return collectionState;
}

ResolvedViewAggExState::ResolvedViewAggExState(AggExState&& baseState,
                                               const AggCatalogState& aggCatalogState,
                                               const ViewDefinition& view)
    : AggExState(std::move(baseState)),
      _originalAggReqDerivatives(std::move(_aggReqDerivatives)),
      _resolvedNamespace(uassertStatusOK(aggCatalogState.resolveView(
          _opCtx,
          _originalAggReqDerivatives->request.getNamespace(),
          view.timeseries() ? _originalAggReqDerivatives->request.getCollation() : boost::none))),
      _resolvedViewRequest_DO_NOT_USE_DIRECTLY(PipelineResolver::buildRequestWithResolvedPipeline(
          _ifrContext, _resolvedNamespace, _originalAggReqDerivatives->request)),
      _resolvedViewLiteParsedPipeline_DO_NOT_USE_DIRECTLY(
          _resolvedViewRequest_DO_NOT_USE_DIRECTLY,
          true,
          LiteParserOptions{.ifrContext = _ifrContext}) {
    bool isExplain = _originalAggReqDerivatives->request.getExplain().get_value_or(false);
    uassert(std::move(_resolvedNamespace),
            "Explain of a resolved view must be executed by mongos",
            !ShardingState::get(_opCtx)->enabled() || !isExplain);

    // Parse the resolved view into a new AggregationRequestDerivatives object.
    _aggReqDerivatives = std::make_unique<AggregateRequestDerivatives>(
        _resolvedViewRequest_DO_NOT_USE_DIRECTLY,
        _resolvedViewLiteParsedPipeline_DO_NOT_USE_DIRECTLY);

    setExecutionNss(_resolvedNamespace.getResolvedNamespace());
}

StatusWith<std::unique_ptr<ResolvedViewAggExState>> ResolvedViewAggExState::create(
    std::shared_ptr<AggExState> aggExState, const AggCatalogState& aggCatalogState) {
    invariant(aggCatalogState.lockAcquired());

    // Resolve the request's collation and check that the default collation of 'view' is compatible
    // with the operation's collation. The collation resolution and check are both skipped if the
    // request did not specify a collation.
    tassert(10240800, "Expected a view", aggCatalogState.getMainCollectionOrView().isView());
    const auto& viewDefinition =
        aggCatalogState.getMainCollectionOrView().getView().getViewDefinition();

    if (!aggExState->getRequest().getCollation().get_value_or(BSONObj()).isEmpty()) {
        auto [collatorToUse, collatorToUseMatchesDefault] = aggCatalogState.resolveCollator();
        if (!CollatorInterface::collatorsMatch(viewDefinition.defaultCollator(),
                                               collatorToUse.get()) &&
            !viewDefinition.timeseries()) {
            return {ErrorCodes::OptionNotSupportedOnView,
                    "Cannot override a view's default collation"};
        }
    }

    // Create the ResolvedViewAggExState object which will resolve the view upon
    // initialization.
    return std::make_unique<ResolvedViewAggExState>(
        std::move(*aggExState), aggCatalogState, viewDefinition);
}

ScopedSetShardRole ResolvedViewAggExState::setShardRole(const CollectionRoutingInfo& cri) {
    const NamespaceString& underlyingNss = getExecutionNss();

    const auto optPlacementConflictTimestamp = [&]() {
        auto originalShardVersion =
            OperationShardingState::get(_opCtx).getShardVersion(getOriginalNss());

        // Since for requests on timeseries namespaces the ServiceEntryPoint installs shard
        // version on the buckets collection instead of the viewNss.
        // TODO: SERVER-80719 Remove this.
        if (!originalShardVersion && underlyingNss.isTimeseriesBucketsCollection()) {
            originalShardVersion =
                OperationShardingState::get(_opCtx).getShardVersion(underlyingNss);
        }

        return originalShardVersion ? originalShardVersion->placementConflictTime_DEPRECATED()
                                    : boost::none;
    }();

    if (cri.hasRoutingTable()) {
        const auto myShardId = ShardingState::get(_opCtx)->shardId();

        auto sv = cri.getShardVersion(myShardId);
        if (optPlacementConflictTimestamp) {
            sv.setPlacementConflictTime_DEPRECATED(*optPlacementConflictTimestamp);
        }
        return ScopedSetShardRole(
            _opCtx, underlyingNss, /*shardVersion=*/sv, /*databaseVersion=*/boost::none);
    } else {
        auto sv = ShardVersion::UNTRACKED();
        auto dbv = cri.getDbVersion();
        if (optPlacementConflictTimestamp) {
            sv.setPlacementConflictTime_DEPRECATED(*optPlacementConflictTimestamp);
            dbv.setPlacementConflictTime_DEPRECATED(*optPlacementConflictTimestamp);
        }
        return ScopedSetShardRole(
            _opCtx, underlyingNss, /*shardVersion=*/sv, /*databaseVersion=*/dbv);
    }
}

void AggCatalogState::maybeProactivelyResolveInvolvedNamespaces(AggExState& aggExState) {
    OperationContext* opCtx = aggExState.getOpCtx();
    const auto& ifrContext = aggExState.getIfrContext();
    const bool extensionsInsideHybridSearchEnabled = ifrContext &&
        ifrContext->getSavedFlagValue(feature_flags::gFeatureFlagExtensionsInsideHybridSearch);
    // Only kick back when the request came from a router. On standalone mongod (or direct shard
    // connections), there is no mongos to receive the ResolvedView exception — the existing
    // ExpressionContext view-resolution path handles those cases in-line.
    const bool fromRouter = OperationShardingState::get(opCtx).shouldBeTreatedAsFromRouter(opCtx);

    // The merging half of a sharded aggregation is dispatched by mongos with a leading
    // $mergeCursors, but - because it merges already-established cursors rather than targeting a
    // versioned collection - it carries no shard/database version, so shouldBeTreatedAsFromRouter()
    // returns false for it. A mongos is nonetheless present to receive a kickback, and the merging
    // pipeline is the only place a merge-stage $lookup/$unionWith foreign view surfaces as an
    // involved namespace. Treat it as from-router so the proactive resolver inspects those
    // namespaces and can kick the view resolution back to mongos.
    const auto& lpp = aggExState.getOriginalLiteParsedPipeline();
    if (!extensionsInsideHybridSearchEnabled || (!fromRouter && !lpp.isMergePipeline())) {
        return;
    }

    const bool mainIsView = shouldExpandMainView();
    if (lpp.getInvolvedNamespaces().empty() && !mainIsView) {
        return;
    }

    auto resolvedMap = getResolvedInvolvedNamespaces(opCtx);

    // Used to validate that every involved namespace uses the same collation as the top-level
    // namespace does.
    boost::optional<BSONObj> operationCollationSpec;

    if (mainIsView) {
        auto mainViewResolved = uassertStatusOK(
            resolveView(opCtx, aggExState.getExecutionNss(), /*timeSeriesCollator=*/boost::none));
        operationCollationSpec = mainViewResolved.getDefaultCollation();
        LiteParsedPipeline mainViewLpp(mainViewResolved.getResolvedNamespace(),
                                       mainViewResolved.getBsonPipeline(),
                                       /*isRunningAgainstView_ForHybridSearch=*/false,
                                       LiteParserOptions{.ifrContext = ifrContext});
        const auto& namespacesSet = mainViewLpp.getInvolvedNamespaces();
        std::deque<NamespaceString> namespaces(namespacesSet.begin(), namespacesSet.end());
        uassertStatusOK(extendResolvedNamespaces(opCtx, std::move(namespaces), resolvedMap));
    } else {
        auto resolvedCollator = resolveCollator();
        operationCollationSpec =
            resolvedCollator.first ? resolvedCollator.first->getSpec().toBSON() : BSONObj();
    }

    auto* collatorFactory = CollatorFactoryInterface::get(opCtx->getServiceContext());
    std::unique_ptr<CollatorInterface> operationCollator;
    if (operationCollationSpec && !operationCollationSpec->isEmpty()) {
        operationCollator = uassertStatusOK(collatorFactory->makeFromBSON(*operationCollationSpec));
    }

    stdx::unordered_set<NamespaceString> writeTargetNamespaces;
    for (const auto& stage : lpp.getStages()) {
        if (stage->isWriteStage()) {
            auto stageInvolved = stage->getInvolvedNamespaces();
            writeTargetNamespaces.insert(stageInvolved.begin(), stageInvolved.end());
        }
    }

    std::vector<ResolvedNamespace> viewEntries;
    for (const auto& [userNss, rn] : resolvedMap) {
        if (rn.getNamespace() == rn.getResolvedNamespace()) {
            continue;
        }
        if (writeTargetNamespaces.contains(userNss)) {
            continue;
        }
        std::unique_ptr<CollatorInterface> viewCollator;
        if (const BSONObj& viewCollation = rn.getDefaultCollation(); !viewCollation.isEmpty()) {
            viewCollator = uassertStatusOK(collatorFactory->makeFromBSON(viewCollation));
        }
        uassert(ErrorCodes::OptionNotSupportedOnView,
                str::stream() << "Cannot override a view's default collation for view "
                              << userNss.toStringForErrorMsg(),
                CollatorInterface::collatorsMatch(viewCollator.get(), operationCollator.get()));

        ResolvedNamespaceViewOptions opts{
            .collUUID = rn.getCollUUID(),
            .involvedNamespaceIsAView = true,
            .timeseriesMetadata = rn.getTimeseriesViewMetadata(),
        };
        viewEntries.emplace_back(userNss,
                                 rn.getResolvedNamespace(),
                                 rn.getBsonPipeline(),
                                 rn.getDefaultCollation(),
                                 std::move(opts));
    }
    if (viewEntries.empty()) {
        return;
    }

    if (shouldExpandMainView()) {
        auto topLevelResolved = uassertStatusOK(
            resolveView(opCtx, aggExState.getExecutionNss(), /*timeSeriesCollator=*/boost::none));
        topLevelResolved.setAdditionalResolvedNamespaces(std::move(viewEntries));
        uassertStatusOK(Status(std::move(topLevelResolved),
                               "Involved namespaces include views; kickback to mongos with "
                               "top-level view folded in"));
    } else {
        uassertStatusOK(Status(ResolvedNamespace::makeWithSentinelPrimary(std::move(viewEntries)),
                               "Involved namespaces include views; kickback to mongos"));
    }
}

bool AggCatalogState::shouldExpandMainView() const {
    if (!lockAcquired() || !getMainCollectionOrView().isView()) {
        return false;
    }
    // $collStats is supported directly on a view namespace, so its presence at the start of the
    // pipeline avoids expansion — except on timeseries views, where the user-facing view is
    // abstracted over a buckets collection the server must resolve to.
    return !_aggExState.startsWithCollStats() ||
        getMainCollectionOrView().getView().getViewDefinition().timeseries();
}

bool AggCatalogState::requiresExtendedRangeSupportForTimeseries(
    const ResolvedNamespaceMap& resolvedNamespaces) const {
    auto requiresExtendedRange = false;

    // Check the in-memory collections.
    getCollections().forEach([&](const CollectionPtr& coll) {
        if (coll->getRequiresTimeseriesExtendedRangeSupport()) {
            requiresExtendedRange = true;
        }
    });

    // It's possible that an involved nss resolves to a timeseries collection that requires extended
    // range support (e.g. in the foreign coll of a $lookup), so we check for that as well.
    if (!requiresExtendedRange) {
        for (auto& [_, resolvedNs] : resolvedNamespaces) {
            const auto& nss = resolvedNs.getResolvedNamespace();
            auto readTimestamp = shard_role_details::getRecoveryUnit(_aggExState.getOpCtx())
                                     ->getPointInTimeReadTimestamp();
            auto collPtr = CollectionPtr(getCatalog()->establishConsistentCollection(
                _aggExState.getOpCtx(), NamespaceStringOrUUID(nss), readTimestamp));
            if (collPtr && collPtr->getRequiresTimeseriesExtendedRangeSupport()) {
                requiresExtendedRange = true;
                break;
            }
        }
    }

    return requiresExtendedRange;
}

boost::intrusive_ptr<ExpressionContext> AggCatalogState::createExpressionContext() {
    auto [collator, collationMatchesDefault] = resolveCollator();
    // If any involved collection contains extended-range data, set a flag which individual
    // DocumentSource parsers can check. Route through the memoized accessor so that if the
    // proactive kickback path already resolved involved namespaces earlier in _runAggregate(), we
    // reuse that result rather than re-walking the catalog.
    ResolvedNamespaceMap resolvedNamespaces = getResolvedInvolvedNamespaces(_aggExState.getOpCtx());
    if (_aggExState.isView() && !resolvedNamespaces.contains(_aggExState.getOriginalNss())) {
        // Insert the top level view for subpipelines reparsed from BSON like $facet.
        auto resolvedNsForEntry = _aggExState.getResolvedNamespace();
        resolvedNsForEntry.setCollUUID(getUUID());
        PipelineResolver::insertTopLevelViewEntry(resolvedNamespaces,
                                                  _aggExState.getOriginalNss(),
                                                  std::move(resolvedNsForEntry),
                                                  getIfrContext());
    }
    auto requiresExtendedRange = requiresExtendedRangeSupportForTimeseries(resolvedNamespaces);

    const auto& mainNss = _aggExState.hasChangeStream() ? _aggExState.getOriginalNss()
                                                        : _aggExState.getExecutionNss();

    ExpressionContextBuilder builder;
    builder
        .fromRequest(_aggExState.getOpCtx(), _aggExState.getRequest(), allowDiskUseByDefault.load())
        .collator(std::move(collator))
        .collUUID(getUUID())
        .mongoProcessInterface(MongoProcessInterface::create(_aggExState.getOpCtx()))
        .mayDbProfile(CurOp::get(_aggExState.getOpCtx())->dbProfileLevel() > 0)
        .ns(mainNss)
        .resolvedNamespace(std::move(resolvedNamespaces))
        .originalNs(_aggExState.getOriginalNss())
        .requiresTimeseriesExtendedRangeSupport(requiresExtendedRange)
        .tmpDir(boost::filesystem::path(storageGlobalParams.dbpath) / "_tmp")
        .collationMatchesDefault(collationMatchesDefault)
        .explain(_aggExState.getVerbosity())
        .ifrContext(_aggExState.getIfrContext());

    if (feature_flags::gFeatureFlagPathArrayness.isEnabled()) {
        const auto& mainColl = getCollections().getMainCollection();
        const auto& secondaryAcq = getCollections().getSecondaryCollectionAcquisitions();

        stdx::unordered_map<NamespaceString, std::shared_ptr<const PathArrayness>>
            pathArraynessForNss;
        // For change streams, the acquired main collection is the oplog, not the user-facing
        // namespace in `mainNss`.
        if (mainColl && !_aggExState.hasChangeStream()) {
            tassert(12502301,
                    str::stream() << "Main collection namespace '"
                                  << mainColl->ns().toStringForErrorMsg()
                                  << "' does not match ExpressionContext namespace '"
                                  << mainNss.toStringForErrorMsg() << "'",
                    mainColl->ns() == mainNss);
            pathArraynessForNss.emplace(mainNss,
                                        CollectionQueryInfo::get(mainColl).getPathArrayness());
        }
        for (const auto& [nss, acq] : secondaryAcq) {
            const auto& coll = acq.getCollectionPtr();
            if (!coll) {
                continue;
            }
            pathArraynessForNss.emplace(nss, CollectionQueryInfo::get(coll).getPathArrayness());
        }

        // TODO: SERVER-111384: When removing feature flag, we can collapse the builder into one
        // chained call.
        builder.pathArraynessForNss(std::move(pathArraynessForNss));
    }

    auto expCtx = builder.build();

    if (feature_flags::gFeatureFlagQueryTypeInference.checkEnabled()) {
        const auto& mainColl = getCollections().getMainCollection();
        // For change streams, the acquired main collection is the oplog, not the user-facing
        // namespace in `mainNss`, so its validator-derived schema must not be registered for
        // `mainNss`.
        if (mainColl && !_aggExState.hasChangeStream()) {
            expCtx->setSchemaTypeInfoForNss(mainNss,
                                            CollectionQueryInfo::get(mainColl).getSchemaTypeInfo());
        }
        for (const auto& [nss, acq] : getCollections().getSecondaryCollectionAcquisitions()) {
            const auto& coll = acq.getCollectionPtr();
            if (coll) {
                expCtx->setSchemaTypeInfoForNss(nss,
                                                CollectionQueryInfo::get(coll).getSchemaTypeInfo());
            }
        }
    }

    if (_aggExState.getRequest().getIsHybridSearch()) {
        expCtx->setIsHybridSearch();
    }

    return expCtx;
}

BSONObj AggCatalogState::getShardKey() const {
    if (lockAcquired() && getMainCollectionOrView().isCollection()) {
        const auto& mainCollShardingDescription =
            getMainCollectionOrView().getCollection().getShardingDescription();
        if (mainCollShardingDescription.isSharded()) {
            return mainCollShardingDescription.getShardKeyPattern().toBSON();
        }
    }
    return BSONObj();
}

void AggCatalogState::validate() const {
    const bool isTimeseriesQuery = isTimeseries();
    uassert(10557301,
            "$rankFusion and $scoreFusion are unsupported on timeseries collections",
            !(_aggExState.isHybridSearchPipeline() && isTimeseriesQuery));
    uassert(11574101,
            "mapReduce on a timeseries collection is not supported",
            !(_aggExState.getRequest().getIsMapReduceCommand() && isTimeseriesQuery));

    if (_aggExState.getRequest().getResumeAfter() || _aggExState.getRequest().getStartAt()) {
        uassert(12848201,
                "$_resumeAfter is not supported for collectionless aggregations",
                !isCollectionlessAggregation());
        const auto& collectionOrView = getMainCollectionOrView();
        uassert(ErrorCodes::InvalidPipelineOperator,
                "$_resumeAfter is not supported on timeseries collections",
                !isTimeseriesQuery
                    // Consider special case where user queries directly on underlying bucket ns
                    // for a view-ful timeseries. The $_resumeAfter token should still be allowed
                    // here. This is equivalent to querying on a timeseries coll with 'rawData'
                    // true. Even though in a normal view-ful timeseries query we will end up here
                    // after view resolution with the execution nss being the ts bucket collection,
                    // this assertion will have tripped on the first round before view resolution.
                    // TODO SERVER-111172: Remove this clause when 9.0 is LTS.
                    || _aggExState.getExecutionNss().isTimeseriesBucketsCollection());
        uassert(ErrorCodes::InvalidPipelineOperator,
                "$_resumeAfter is not supported on view",
                !collectionOrView.isView());
        const bool isClusteredCollection = collectionOrView.collectionExists() &&
            collectionOrView.getCollection().getCollectionPtr()->isClustered();
        uassertStatusOK(query_request_helper::validateResumeInput(
            _aggExState.getOpCtx(),
            _aggExState.getRequest().getResumeAfter() ? *_aggExState.getRequest().getResumeAfter()
                                                      : BSONObj(),
            _aggExState.getRequest().getStartAt() ? *_aggExState.getRequest().getStartAt()
                                                  : BSONObj(),
            isClusteredCollection));
    }

    // If collectionUUID was provided, verify the collection exists and has the expected UUID.
    checkCollectionUUIDMismatch(_aggExState.getOpCtx(),
                                _aggExState.getExecutionNss(),
                                getCollections().getMainCollection(),
                                _aggExState.getRequest().getCollectionUUID());
}

/**
 * Determines the collection type of the query by precedence of various configurations. The order of
 * these checks is critical since there may be overlap (e.g., a view over a virtual collection is
 * classified as a view, as is a view over a timeseries collection).
 */
query_shape::CollectionType AggCatalogState::determineCollectionType() const {
    if (isTimeseries()) {
        // Both a user view over a timeseries collection and a viewful timeseries collection
        // execute through a resolved view, so isView() alone can't distinguish them.
        if (_aggExState.isView()) {
            auto viewDefinition =
                getCatalog()->lookupView(_aggExState.getOpCtx(), _aggExState.getOriginalNss());
            if (viewDefinition && !viewDefinition->timeseries()) {
                return query_shape::CollectionType::kView;
            }
        }

        return query_shape::CollectionType::kTimeseries;
    }

    if (_aggExState.isView()) {
        return query_shape::CollectionType::kView;
    }

    if (_aggExState.getExecutionNss().isCollectionlessAggregateNS()) {
        // Note that the notion of "collectionless" here is different from how the word is used for
        // CollectionlessAggCatalogState. In this case we only care if the pipeline lacks a main
        // collection, e.g., '{ aggregate: 1, pipeline: [...] }'. It might be accessing secondary
        // collections via $lookup, but we still consider it collectionless for purposes of
        // determining the collection type.
        return query_shape::CollectionType::kVirtual;
    }

    if (_aggExState.hasChangeStream()) {
        return query_shape::CollectionType::kChangeStream;
    }

    query_shape::CollectionType type = query_shape::CollectionType::kUnknown;
    if (lockAcquired()) {
        type = getMainCollectionType();
        // In the case that the collection type is timeseries,
        // and 'rawData' has been specified, the collection type is considered to be 'kCollection'.
        // Even though previously we checked if 'isTimeseries()', this will return false
        // in the case that 'rawData' was specified.
        if (type == query_shape::CollectionType::kTimeseries &&
            isRawDataOperation(_aggExState.getOpCtx())) {
            type = query_shape::CollectionType::kCollection;
        }
    }

    return type;
}

std::unique_ptr<AggCatalogState> AggCatalogStateFactory::createDefaultAggCatalogState(
    const AggExState& aggExState) {
    return std::make_unique<DefaultAggCatalogState>(aggExState);
}

std::unique_ptr<AggCatalogState> AggCatalogStateFactory::createOplogAggCatalogState(
    const AggExState& aggExState) {
    return std::make_unique<OplogAggCatalogState>(aggExState);
}

std::unique_ptr<AggCatalogState> AggCatalogStateFactory::createCollectionlessAggCatalogState(
    const AggExState& aggExState) {
    auto cs = std::make_unique<CollectionlessAggCatalogState>(aggExState);
    tassert(6235101, "A collection-less aggregate should not take any locks", !cs->lockAcquired());
    return cs;
}

}  // namespace mongo
