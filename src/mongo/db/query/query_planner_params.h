// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/exec/plan_cache_util.h"
#include "mongo/db/query/canonical_distinct.h"
#include "mongo/db/query/canonical_query.h"
#include "mongo/db/query/collation/collation_index_key.h"
#include "mongo/db/query/collation/collator_interface.h"
#include "mongo/db/query/compiler/metadata/index_entry.h"
#include "mongo/db/query/compiler/stats/collection_statistics.h"
#include "mongo/db/query/index_hint.h"
#include "mongo/db/query/multiple_collection_accessor.h"
#include "mongo/db/query/plan_ranking/plan_ranker_reason.h"
#include "mongo/db/query/query_execution_knobs_gen.h"
#include "mongo/db/query/query_feature_flags_gen.h"
#include "mongo/db/query/query_integration_knobs_gen.h"
#include "mongo/db/query/query_knobs/query_knob_configuration.h"
#include "mongo/db/query/query_optimization_knobs_gen.h"
#include "mongo/db/shard_role/shard_catalog/clustered_collection_options_gen.h"
#include "mongo/db/shard_role/shard_catalog/collection.h"
#include "mongo/util/modules.h"

#include <vector>

namespace mongo {

/**
 * Struct containing basic stats about a collection useful for query planning.
 */
struct PlannerCollectionInfo {
    // The number of records in the collection.
    long long noOfRecords{0};

    // The approximate size of the collection in bytes.
    long long approximateDataSizeBytes{0};

    // The allocated storage size in bytes.
    long long storageSizeBytes{0};

    // Whether this is a timeseries collection. This is sometimes used in planning decisions.
    bool isTimeseries = false;
};

/**
 * Struct containing information about collections (such as the 'from' collection in
 * $lookup) useful for query planning.
 */
struct CollectionInfo {
    CollectionInfo() = default;
    CollectionInfo(const CollectionInfo&) = delete;
    CollectionInfo& operator=(const CollectionInfo&) = delete;
    CollectionInfo(CollectionInfo&& other) noexcept = default;
    CollectionInfo& operator=(CollectionInfo&&) noexcept = default;

    // See QueryPlannerParams::Options.
    // For secondary collections, this is currently unused (but may still be populated).
    size_t options{0 /* DEFAULT */};

    // Indexes available for planning.
    std::vector<IndexEntry> indexes{};

    bool exists{true};

    // Basic collection stats for a given collection.
    PlannerCollectionInfo stats{};

    // TODO SERVER-85321 Centralize the COLLSCAN direction hinting mechanism.
    // Optional hint for specifying the allowed collection scan direction. Unlike cursor '$natural'
    // hints, this does not force the planner to prefer collection scans over other candidate
    // solutions. This is currently used for applying query settings '$natural' hints.
    boost::optional<NaturalOrderHint::Direction> collscanDirection = boost::none;

    // Histogram-based statistics for fields in the collection.
    std::unique_ptr<stats::CollectionStatistics> collStats{nullptr};

    // The collection's estimated data size in bytes, captured when COLLECTION_EXCEEDS_SCAN_BYTES
    // or its dry-run variant is set, for use in dry-run/rejection LOGV2 logging.
    long long maxEstimatedScanBytesCollectionSize{0};

    // The configured maxEstimatedScanBytes threshold, captured alongside the above.
    long long maxEstimatedScanBytesThreshold{0};
};

// This holds information about the internal traversal preference used for time series. If we choose
// an index that involves fields we're interested in, we prefer a specific direction to avoid a
// blocking sort.
struct TraversalPreference {
    // If we end up with an index that provides {sortPattern}, we prefer to scan it in direction
    // {direction}.
    BSONObj sortPattern;
    int direction;
    // Cluster key for the collection this query accesses (for time-series it's control.min.time).
    // If a collection scan is chosen, this will be compared against the sortPattern to see if we
    // can satisfy the traversal preference.
    std::string clusterField;
};

struct [[MONGO_MOD_NEEDS_REPLACEMENT]] QueryPlannerParams {
    enum Options {
        // You probably want to set this.
        DEFAULT = 0,

        // Set this if you don't want a table scan.
        // See http://docs.mongodb.org/manual/reference/parameters/
        // Beware: setting only this option can still lead to 'CLUSTERED_IXSCAN' plans. To avoid
        // creating such plans, the option 'STRICT_NO_TABLE_SCAN' should be used together with this
        // option.
        NO_TABLE_SCAN = 1,

        // Set this if you *always* want a collscan outputted, even if there's an ixscan.  This
        // makes ranking less accurate, especially in the presence of blocking stages.
        INCLUDE_COLLSCAN = 1 << 1,

        // Set this if you're running on a sharded cluster.  We'll add a "drop all docs that
        // shouldn't be on this shard" stage before projection.
        //
        // In order to set this, you must check the collectionAcquisition isSharded() value in the
        // same lock that you use to build the query executor. You must also wrap the PlanExecutor
        // in a ClientCursor within the same lock.
        //
        // See the comment on ShardFilterStage for details.
        INCLUDE_SHARD_FILTER = 1 << 2,

        // Set this if you want to turn on index intersection.
        INDEX_INTERSECTION = 1 << 3,

        // Set this to generate covered whole IXSCAN plans.
        GENERATE_COVERED_IXSCANS = 1 << 4,

        // Set this to track the most recent timestamp seen by this cursor while scanning the
        // oplog.
        TRACK_LATEST_OPLOG_TS = 1 << 5,

        // Set this so that collection scans on the oplog wait for visibility before reading.
        OPLOG_SCAN_WAIT_FOR_VISIBLE = 1 << 6,

        // Set this so that tryGetQuerySolutionForDistinct() will only use a plan that _guarantees_
        // it will return exactly one document per value of the distinct field. See the comments
        // above the declaration of tryGetQuerySolutionForDistinct() for more detail.
        STRICT_DISTINCT_ONLY = 1 << 7,

        // Set this on an oplog scan to uassert that the oplog has not already rolled over the
        // minimum 'ts' timestamp specified in the query.
        ASSERT_MIN_TS_HAS_NOT_FALLEN_OFF_OPLOG = 1 << 8,

        // Instruct the plan enumerator to enumerate contained $ors in a special order. $or
        // enumeration can generate an exponential number of plans, and is therefore limited at some
        // arbitrary cutoff controlled by a parameter. When this limit is hit, the order of
        // enumeration is important. For example, a query like the following has a "contained $or"
        // (within an $and):
        // {a: 1, $or: [{b: 1, c: 1}, {b: 2, c: 2}]}
        // For this query if there are indexes a_b={a: 1, b: 1} and a_c={a: 1, c: 1}, the normal
        // enumeration order would output assignments [a_b, a_b], [a_c, a_b], [a_b, a_c], then [a_c,
        // a_c]. This flag will instruct the enumerator to instead prefer a different order. It's
        // hard to summarize, but perhaps the phrases "lockstep enumeration", "simultaneous
        // advancement", or "parallel iteration" will help the reader. The effect is to give earlier
        // enumeration to plans which use the same index of alternative across all branches. In this
        // order, we would get assignments [a_b, a_b], [a_c, a_c], [a_c, a_b], then [a_b, a_c]. This
        // is thought to be helpful in general, but particularly in cases where all children of the
        // $or use the same fields and have the same indexes available, as in this example.
        ENUMERATE_OR_CHILDREN_LOCKSTEP = 1 << 9,

        // Ensure that any plan generated returns data that is "owned." That is, all BSONObjs are
        // in an "owned" state and are not pointing to data that belongs to the storage engine.
        RETURN_OWNED_DATA = 1 << 10,

        // When generating column scan queries, splits match expressions so that the filters can be
        // applied per-column. This is off by default, since the execution side doesn't support it
        // yet.
        GENERATE_PER_COLUMN_FILTERS = 1 << 11,

        // This is an extension to the NO_TABLE_SCAN parameter. This stricter option will also
        // avoid a CLUSTERED_IXSCAN which comes built into a collection scan when the collection is
        // clustered.
        STRICT_NO_TABLE_SCAN = 1 << 12,

        // Set this to ignore the query settings imposed constraints over plan selection.
        IGNORE_QUERY_SETTINGS = 1 << 13,

        // Set this if you want the planner to generate a QSN that will be compatible with the
        // SBE stage builder.
        TARGET_SBE_STAGE_BUILDER = 1 << 14,

        // Set when maxEstimatedScanBytes is enabled and the collection exceeds the configured
        // threshold. The planner will refuse to output an unbounded COLLSCAN. Cleared by a
        // $natural hint (command-level or PQS).
        COLLECTION_EXCEEDS_SCAN_BYTES = 1 << 15,

        // Set when maxEstimatedScanBytesDryRun is enabled. Alongside COLLECTION_EXCEEDS_SCAN_BYTES,
        // causes the planner to log and count a would-be rejection instead of actually rejecting
        // the query.
        MAX_ESTIMATED_SCAN_BYTES_DRY_RUN = 1 << 16,

        // The caller will consume all input and can accept results in any order.
        // Eligible scan/fetch pairs may batch and reorder their output.
        CONSUME_ALL_ORDER_INSENSITIVE = 1 << 17,
    };

    /**
     * Struct containing all the arguments that are required for QueryPlannerParams initialization
     * for distinct commands.
     */
    struct ArgsForDistinct {
        OperationContext* opCtx;
        const CanonicalQuery& canonicalQuery;
        const MultipleCollectionAccessor& collections;
        size_t plannerOptions;
        bool flipDistinctScanDirection;
    };

    /**
     * Struct containing all the arguments that are required for QueryPlannerParams initialization
     * for express commands.
     */
    struct ArgsForExpress {
        OperationContext* opCtx;
        const CanonicalQuery& canonicalQuery;
        const MultipleCollectionAccessor& collections;
        size_t plannerOptions;
    };

    /**
     * Struct containing all the arguments required for initializing QueryPlannerParams for commands
     * using the single collection queries. QueryPlannerParams can then be upgraded to support
     * multiple collection ones as well by calling 'fillOutSecondaryCollectionsPlannerParams()'.
     * This can only be done after SBE stages have been pushed down to canonical query.
     */
    struct ArgsForSingleCollectionQuery {
        OperationContext* opCtx;
        const CanonicalQuery& canonicalQuery;
        const MultipleCollectionAccessor& collections;
        size_t plannerOptions = DEFAULT;
        boost::optional<TraversalPreference> traversalPreference = boost::none;
        QueryPlanRankerEnum planRanker = QueryPlanRankerEnum::kMixed;
        bool alwaysFillOutCollectionInfo = false;
    };

    /**
     * Struct containing all the arguments required for initializing QueryPlannerParams when using
     * them to decide if a $lookup stage will be pushed to SBE based on the indexes available on the
     * foreign collection.
     */
    struct ArgsForPushDownStagesDecision {
        OperationContext* opCtx;
        const CanonicalQuery& canonicalQuery;
        const MultipleCollectionAccessor& collections;
        size_t plannerOptions;
    };

    /**
     * Struct containing the necessary arguments for initializing QueryPlannerParams for internal
     * shard key queries.
     */
    struct ArgsForInternalShardKeyQuery {
        size_t plannerOptions;
        IndexEntry indexEntry;
    };

    struct ArgsForTest {};

    /**
     * Initializes query planner parameters by fetching relevant indexes and applying query
     * settings, index filters.
     */
    explicit QueryPlannerParams(ArgsForDistinct&& args);

    /**
     * Initializes query planner parameters by filling collection info and shard filter.
     */
    explicit QueryPlannerParams(const ArgsForExpress& args) : providedOptions(args.plannerOptions) {
        mainCollectionInfo.options = args.plannerOptions;
        fillOutPlannerParamsForExpressQuery(
            args.opCtx, args.canonicalQuery, args.collections.getMainCollection());
    }

    /**
     * Initializes query planner parameters by filling in main collection info and fetching main
     * collection indexes.
     */
    explicit QueryPlannerParams(ArgsForSingleCollectionQuery&& args)
        : providedOptions(args.plannerOptions),
          traversalPreference(std::move(args.traversalPreference)),
          planRanker(args.planRanker),
          alwaysFillOutCollectionInfo(args.alwaysFillOutCollectionInfo) {
        // TODO: SERVER-129697: Remove when the featureFlagCostBasedRanker is removed.
        if (!feature_flags::gFeatureFlagCostBasedRanker.checkEnabled()) {
            planRanker = QueryPlanRankerEnum::kMultiPlanner;
            planRankerOverwriteReason = PlanRankerReason::kCBRFeatureFlagDisabled;
        }
        mainCollectionInfo.options = args.plannerOptions;
        if (!args.collections.hasMainCollection()) {
            return;
        }
        // Prevent histogramCE on queries on internal collections. This is because currently
        // histogramCE will cause queries to fail if the query contains a predicate on a field
        // without a histogram. We don't create histograms on internal collections. To prevent such
        // queries from failing, we use multiplanning in this case.
        if (planRanker == QueryPlanRankerEnum::kCostBased &&
            args.canonicalQuery.getExpCtx()->getQueryKnobConfiguration().getCBRCEMode() ==
                QueryCBRCEModeEnum::kHistogramCE &&
            args.canonicalQuery.nss().dbName().isInternalDb()) {
            planRanker = QueryPlanRankerEnum::kMultiPlanner;
            planRankerOverwriteReason = PlanRankerReason::kHistogramCEInternalColl;
        }
        fillOutPlannerParamsForExpressQuery(
            args.opCtx, args.canonicalQuery, args.collections.getMainCollection());
        fillOutMainCollectionPlannerParams(
            args.opCtx, args.canonicalQuery, args.collections, isCBREnabled());
    }

    /**
     * Initializes query planner parameters needed to compute secondaryCollectionsInfo. This is used
     * when deciding whether lookup will be pushed to SBE using the available indexes. We do not
     * need to fill any information for the main collection since we only need information for the
     * secondary collections.
     */
    explicit QueryPlannerParams(ArgsForPushDownStagesDecision&& args)
        : providedOptions(args.plannerOptions) {
        mainCollectionInfo.options = args.plannerOptions;
        if (!args.collections.hasMainCollection()) {
            return;
        }

        fillOutPlannerParamsForExpressQuery(
            args.opCtx, args.canonicalQuery, args.collections.getMainCollection());
    }

    /**
     * Initializes query planner parameters by simply inserting the provided index entry.
     */
    explicit QueryPlannerParams(ArgsForInternalShardKeyQuery&& args)
        : providedOptions(args.plannerOptions) {
        mainCollectionInfo.options = args.plannerOptions;
        mainCollectionInfo.indexes.push_back(std::move(args.indexEntry));
    }

    explicit QueryPlannerParams(ArgsForTest&& args) {
        mainCollectionInfo.options = DEFAULT;
        // ArgsForTest does not populate collStats or other CBR infrastructure, so CBR code
        // paths must not be triggered.
        planRanker = QueryPlanRankerEnum::kMultiPlanner;
    }

    QueryPlannerParams(const QueryPlannerParams&) = delete;
    QueryPlannerParams& operator=(const QueryPlannerParams& other) = delete;

    QueryPlannerParams(QueryPlannerParams&&) = default;
    QueryPlannerParams& operator=(QueryPlannerParams&& other) = default;

    /**
     * Fills planner parameters for the secondary collections if there is a pipeline in
     * canonicalQuery.
     */
    void fillOutSecondaryCollectionsPlannerParams(OperationContext* opCtx,
                                                  const CanonicalQuery& canonicalQuery,
                                                  const MultipleCollectionAccessor& collections);

    /**
     * Fills planner parameters for the secondary collections.
     */
    void fillOutSecondaryCollectionsInfo(OperationContext* opCtx,
                                         const CanonicalQuery& canonicalQuery,
                                         const MultipleCollectionAccessor& collections,
                                         bool includeSizeStats);

    /**
     * This method updates this QueryPlannerParams object as needed so that it can be used with
     * the SBE engine.
     */
    void setTargetSbeStageBuilder(const CanonicalQuery& canonicalQuery,
                                  const MultipleCollectionAccessor& collections);

    /**
     * If query supports index filters, filters params.indices according to the configuration. In
     * addition, sets that there were index filters.
     * NOTE: method is marked public for testing purposes only.
     */
    void applyIndexFilters(const CanonicalQuery& canonicalQuery, const CollectionPtr& collection);

    // Options as provided when constructing the params, without any collection specific
    // modifications.
    size_t providedOptions = DEFAULT;

    CollectionInfo mainCollectionInfo;

    // What's our shard key?  If INCLUDE_SHARD_FILTER is set we will create a shard filtering
    // stage.  If we know the shard key, we can perform covering analysis instead of always
    // forcing a fetch.
    BSONObj shardKey;

    // Specifies the clusteredIndex information necessary to utilize the cluster key in bounded
    // collection scans and other query operations.
    boost::optional<ClusteredCollectionInfo> clusteredInfo = boost::none;

    // Specifies the collator information necessary to utilize the cluster key in bounded
    // collection scans and other query operations.
    const CollatorInterface* clusteredCollectionCollator = nullptr;

    // List of information about any secondary collections that can be executed against.
    std::map<NamespaceString, CollectionInfo> secondaryCollectionsInfo;

    boost::optional<TraversalPreference> traversalPreference = boost::none;

    // Size of available memory in bytes.
    long long availableMemoryBytes{0};

    // TODO: SERVER-88503 Remove Index Filters feature.
    // Were index filters applied to indices?
    bool indexFiltersApplied{false};

    // Were query settings applied?
    bool querySettingsApplied{false};

    QueryPlanRankerEnum planRanker{QueryPlanRankerEnum::kMixed};

    // Set when construction overwrites 'planRanker' to a value other than the one the
    // internalQueryPlanRanker knob requested (feature flag off, histogramCE on an internal
    // database). After such an overwrite the source of the knob's value is not recoverable from
    // 'planRanker' alone, so the reason for the value change is recorded here and emitted as
    // rankerChoice.reason V3 explain field.
    boost::optional<PlanRankerReason> planRankerOverwriteReason;

    /**
     * The reason dictated by configuration alone, when configuration alone dictates the ranker
     * choice. Three possible outcomes:
     * - the overwrite reason if QueryPlannerParams constructor overrode the query knob,
     * - kQueryPlanRankerKnob if the knob explicitly picked a ranker
     * - none when the choice is deferred to a planning-time decision (mixed)
     */
    boost::optional<PlanRankerReason> getPlanRankerReasonFromConfig() const {
        if (planRankerOverwriteReason) {
            return planRankerOverwriteReason;
        }
        if (planRanker == QueryPlanRankerEnum::kMultiPlanner ||
            planRanker == QueryPlanRankerEnum::kCostBased) {
            return PlanRankerReason::kQueryPlanRankerKnob;
        }
        return boost::none;
    }

    bool isCBREnabled() const {
        return planRanker != QueryPlanRankerEnum::kMultiPlanner;
    }

    struct ReplanningData {
        std::string replanReason;
        plan_cache_util::CacheMode shouldCache;
        size_t oldPlanHash;
    };
    // Populated if we are replanning.
    boost::optional<ReplanningData> replanningData = boost::none;

    // If true, the planner will always fill out collection info for the main collection, even if it
    // is an _id hack query which would normally skip getting collection info from the catalog. This
    // is used for the SbeSingleDocumentLookupExecutor which invokes the QueryPlanner on an _id hack
    // eligible query but still expects the planner to construct a plan.
    bool alwaysFillOutCollectionInfo = false;

    // Whether plan ranking asks QueryPlanner::plan() for CBR-only candidate plans. Read only by
    // PlanRanker::rankPlans and getBestCBRPlan. Nothing sets it in production yet: it exists so
    // unit tests can exercise the mechanism before the knob lands.
    // TODO SERVER-140546: remove this field; the two readers will read the collection scan knob
    // from the query's knob configuration instead.
    bool enumerateCBROnlyPlans = false;

private:
    bool requiresShardFiltering(const CanonicalQuery& canonicalQuery,
                                const CollectionPtr& collection);

    MONGO_COMPILER_ALWAYS_INLINE
    void fillOutPlannerParamsForExpressQuery(OperationContext* opCtx,
                                             const CanonicalQuery& canonicalQuery,
                                             const CollectionPtr& collection) {
        if (requiresShardFiltering(canonicalQuery, collection)) {
            // This query may have been issued to multiple shards.
            // Knowing the shardKey may avoid fetching the document to apply shard filtering
            // e.g., if an ixscan will provide all required fields.
            shardKey = collection.getShardKeyPattern().toBSON();
        } else {
            // A shard filter was not requested, or is not required - clear the flag.
            mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_SHARD_FILTER;
        }

        if (collection->isClustered()) {
            clusteredInfo = collection->getClusteredInfo();
            clusteredCollectionCollator = collection->getDefaultCollator();
        }
    }

    /**
     * Fills planner parameters for the main collection.
     */
    void fillOutMainCollectionPlannerParams(OperationContext* opCtx,
                                            const CanonicalQuery& canonicalQuery,
                                            const MultipleCollectionAccessor& collections,
                                            bool cbrEnabled);

    /**
     * Applies query settings to the main collection if applicable. If not, tries to apply index
     * filters.
     */
    void applyQuerySettingsOrIndexFiltersForMainCollection(
        const CanonicalQuery& canonicalQuery, const MultipleCollectionAccessor& collections);

    /**
     * Applies 'indexHints' query settings for the given 'collection'.In addition, sets that there
     * were query settings applied.
     */
    void applyQuerySettingsForCollection(
        const CanonicalQuery& canonicalQuery,
        const NamespaceString& nss,
        const query_settings::IndexHintSpecs& indexHintSpecs,
        CollectionInfo& collectionInfo,
        const boost::optional<TimeseriesOptions>& timeseriesOptions);

    void applyQuerySettingsNaturalHintsForCollection(
        const CanonicalQuery& canonicalQuery,
        const std::vector<mongo::IndexHint>& indexHints,
        CollectionInfo& collectionInfo);
};

/**
 * Determines whether or not to wait for oplog visibility for a query. This is only used for
 * collection scans on the oplog.
 */
bool shouldWaitForOplogVisibility(OperationContext* opCtx,
                                  const CollectionPtr& collection,
                                  bool tailable);

/**
 * Converts catalog metadata for an index into an IndexEntry suitable for query planning. Performs
 * index reads (multikey paths for wildcard indexes) and must not be called without storage engine
 * access.
 */
IndexEntry indexEntryFromIndexCatalogEntry(OperationContext* opCtx,
                                           const CollectionPtr& collection,
                                           std::shared_ptr<const IndexCatalogEntry> ice,
                                           const CanonicalQuery& canonicalQuery);

/**
 * Returns the indexes that query settings allow for the collection 'nss', or boost::none if
 * settings don't constrain this collection. In this case, callers must not filter its indexes.
 *
 * 'timeseriesOptions' is the collection's time-series options, if any, so hints written
 * against a time-series view apply to its buckets namespace.
 */
boost::optional<std::vector<IndexHint>> getAllowedIndexesForCollection(
    const NamespaceString& nss,
    const query_settings::IndexHintSpecs& hintSpecs,
    const boost::optional<TimeseriesOptions>& timeseriesOptions);

/**
 * Returns whether the index with 'keyPattern' or 'indexName' appears in 'allowedIndexes'.
 */
bool indexAllowedByQuerySettings(const std::vector<IndexHint>& allowedIndexes,
                                 const BSONObj& keyPattern,
                                 const std::string& indexName);

/**
 * True if the 'notablescan' knob forbids collection scans for the main collection of this
 * query, after applying the knob's exemptions (empty query, system or internal namespaces).
 */
bool noTableScanKnobApplies(const CanonicalQuery& canonicalQuery);

}  // namespace mongo
