// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/query_stats/query_stats.h"

#include "mongo/base/status_with.h"
#include "mongo/bson/bson_validate.h"
#include "mongo/crypto/sha256_block.h"
#include "mongo/db/commands/server_status/server_status_metric.h"
#include "mongo/db/curop.h"
#include "mongo/db/feature_flag.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/partitioned.h"
#include "mongo/db/query/lru_key_value.h"
#include "mongo/db/query/query_feature_flags_gen.h"
#include "mongo/db/query/query_integration_knobs_gen.h"
#include "mongo/db/query/query_knob_descriptors_integration.h"
#include "mongo/db/query/query_stats/q_error_histogram_sink.h"
#include "mongo/db/query/query_stats/query_stats_failed_to_record_info.h"
#include "mongo/db/query/query_stats/query_stats_on_parameter_change.h"
#include "mongo/db/query/query_stats/rate_limiting.h"
#include "mongo/db/query/util/memory_util.h"
#include "mongo/db/service_context.h"
#include "mongo/logv2/log.h"
#include "mongo/platform/atomic.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/buildinfo.h"
#include "mongo/util/decorable.h"
#include "mongo/util/processinfo.h"
#include "mongo/util/synchronized_value.h"

#include <climits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>
#include <absl/hash/hash.h>
#include <boost/none.hpp>
#include <boost/optional/optional.hpp>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQueryStats

namespace mongo::query_stats {

Counter64& queryStatsStoreSizeEstimateBytesMetric =
    *MetricBuilder<Counter64>{"queryStats.queryStatsStoreSizeEstimateBytes"};
Counter64& queryStatsStoreSizeMetric = *MetricBuilder<Counter64>{"queryStats.numEntries"};

const Decorable<ServiceContext>::Decoration<std::unique_ptr<QueryStatsStoreManager>>
    QueryStatsStoreManager::get =
        ServiceContext::declareDecoration<std::unique_ptr<QueryStatsStoreManager>>();

const Decorable<ServiceContext>::Decoration<RateLimiter> QueryStatsStoreManager::getRateLimiter =
    ServiceContext::declareDecoration<RateLimiter>();

const Decorable<ServiceContext>::Decoration<RateLimiter>
    QueryStatsStoreManager::getWriteCmdRateLimiter =
        ServiceContext::declareDecoration<RateLimiter>();

// Fail point to mimic the operation fails during 'registerRequest()'.
MONGO_FAIL_POINT_DEFINE(queryStatsFailToSerializeKey);

namespace {

auto& queryStatsEvictedMetric = *MetricBuilder<Counter64>{"queryStats.numEvicted"};
auto& queryStatsNumPartitionsMetric = *MetricBuilder<Atomic64Metric>{"queryStats.numPartitions"};
auto& queryStatsMaxSizeBytesMetric = *MetricBuilder<Atomic64Metric>{"queryStats.maxSizeBytes"};
auto& queryStatsRateLimitedRequestsMetric =
    *MetricBuilder<Counter64>{"queryStats.numRateLimitedRequests"};
auto& queryStatsStoreWriteErrorsMetric =
    *MetricBuilder<Counter64>{"queryStats.numQueryStatsStoreWriteErrors"};

/**
 * Cap the queryStats store size.
 */
size_t capQueryStatsStoreSize(size_t requestedSize) {
    size_t cappedStoreSize = memory_util::capMemorySize(
        /*requestedSizeBytes=*/requestedSize, /*maximumSizeGB=*/1, /*percentTotalSystemMemory=*/25);
    // If capped size is less than requested size, the queryStats store has been capped at its
    // upper limit.
    if (cappedStoreSize < requestedSize) {
        LOGV2_DEBUG(7106502,
                    1,
                    "The queryStats store size has been capped",
                    "cappedSize"_attr = cappedStoreSize);
    }
    return cappedStoreSize;
}

/**
 * Get the queryStats store size based on the query job's value.
 */
size_t getQueryStatsStoreSize() {
    auto status = memory_util::MemorySize::parse(internalQueryStatsCacheSize.get());
    uassertStatusOK(status);
    size_t requestedSize = memory_util::convertToSizeInBytes(status.getValue());
    return capQueryStatsStoreSize(requestedSize);
}

/**
 * Configure the rate limiter. This reads the configured values from the server parameters. To
 * ensure idempotency when both parameters are set to non-zero values, the sample-based policy takes
 * precedence over the window-based policy.
 */
void configureRateLimiter(ServiceContext* serviceCtx) {
    auto& limiter = QueryStatsStoreManager::getRateLimiter(serviceCtx);

    // This limiter's rate can be overridden per operation via query settings.
    limiter.setSamplingRateKnob(&query_knobs::kQueryStatsSampleRate);

    const auto configuredRateLimit = internalQueryStatsRateLimit.load();
    const auto configuredSamplingRate =
        RateLimiter::roundSampleRateToPerThousand(queryStatsSampleRate.load());

    if (configuredSamplingRate > 0) {
        limiter.configureSampleBased(configuredSamplingRate, SecureRandom().nextInt32());
    } else {
        limiter.configureWindowBased(configuredRateLimit < 0 ? INT_MAX : configuredRateLimit);
    }
}

/**
 * Configure the write command rate limiter. This reads the configured value from the server
 * parameter.
 */
void configureWriteCmdRateLimiter(ServiceContext* serviceCtx) {
    auto& limiter = QueryStatsStoreManager::getWriteCmdRateLimiter(serviceCtx);

    // TODO(SERVER-134995): set the write limiter's sampling-rate knob via setSamplingRateKnob
    // once write commands are query-settings-eligible. Until then its handle(opCtx) consults
    // only the cluster-wide policy.

    const auto configuredSamplingRate =
        RateLimiter::roundSampleRateToPerThousand(queryStatsWriteCmdSampleRate.load());
    limiter.configureSampleBased(configuredSamplingRate, SecureRandom().nextInt32());
}

class QueryStatsOnParamChangeUpdaterImpl final : public query_stats_util::OnParamChangeUpdater {
public:
    void updateCacheSize(ServiceContext* serviceCtx, memory_util::MemorySize memSize) final {
        auto requestedSize = memory_util::convertToSizeInBytes(memSize);
        auto cappedSize = capQueryStatsStoreSize(requestedSize);
        auto& queryStatsStoreManager = QueryStatsStoreManager::get(serviceCtx);
        size_t numEvicted = queryStatsStoreManager->resetSize(cappedSize);
        queryStatsEvictedMetric.increment(numEvicted);
        queryStatsMaxSizeBytesMetric.set(requestedSize);
        // Note this does not re-compute the number of partitions. Doing so would be quite
        // challenging while there is concurrent traffic.
    }

    void updateRateLimiter(ServiceContext* serviceCtx) override {
        configureRateLimiter(serviceCtx);
    }

    void updateWriteCmdRateLimiter(ServiceContext* serviceCtx) override {
        configureWriteCmdRateLimiter(serviceCtx);
    }
};

ServiceContext::ConstructorActionRegisterer queryStatsStoreManagerRegisterer{
    "QueryStatsStoreManagerRegisterer", [](ServiceContext* serviceCtx) {
        query_stats_util::queryStatsStoreOnParamChangeUpdater(serviceCtx) =
            std::make_unique<QueryStatsOnParamChangeUpdaterImpl>();
        size_t size = getQueryStatsStoreSize();
        auto&& globalQueryStatsStoreManager = QueryStatsStoreManager::get(serviceCtx);
        // Initially the queryStats store used the same number of partitions as the plan cache, that
        // is the number of cpu cores. However, with performance investigation we found that when
        // the size of the partitions was too large, it took too long to copy out and read one
        // partition. We are now capping each partition at 16MB (the largest size a query shape can
        // be. If that gives us fewer partitions than we have cores, we set it to match the
        // number of cores. The size needs to be cast to a double since we want to round up the
        // number of partitions, and therefore need to avoid int division.
        size_t numPartitions = std::ceil(double(size) / (16 * 1024 * 1024));
        auto numLogicalCores = ProcessInfo::getNumLogicalCores();
        if (numPartitions < numLogicalCores) {
            numPartitions = numLogicalCores;
        }
        queryStatsMaxSizeBytesMetric.set(size);
        queryStatsNumPartitionsMetric.set(numPartitions);

        globalQueryStatsStoreManager =
            std::make_unique<QueryStatsStoreManager>(size, numPartitions);
        configureRateLimiter(serviceCtx);
        configureWriteCmdRateLimiter(serviceCtx);
    }};

/**
 * Top-level checks for whether the query stats store is enabled. If this returns false, we must go
 * no further.
 */
bool isQueryStatsStoreEnabled(const ServiceContext* serviceCtx) {
    return QueryStatsStoreManager::get(serviceCtx)->getMaxSize() > 0;
}

void updateCursorStatistics(CursorEntry& cursorEntryToUpdate, const QueryStatsSnapshot& snapshot) {
    cursorEntryToUpdate.firstResponseExecMicros.aggregate(
        durationCount<Microseconds>(snapshot.firstResponseExec));
}

void updateQueryExecStatistics(QueryExecEntry& queryExecEntryToUpdate,
                               const QueryStatsSnapshot& snapshot) {
    queryExecEntryToUpdate.docsReturned.aggregate(snapshot.docsReturned);

    queryExecEntryToUpdate.keysExamined.aggregate(snapshot.keysExamined);
    queryExecEntryToUpdate.docsExamined.aggregate(snapshot.docsExamined);
    if (snapshot.cursorStageReturned) {
        if (!queryExecEntryToUpdate.cursorStageReturned) {
            queryExecEntryToUpdate.cursorStageReturned.emplace();
        }
        queryExecEntryToUpdate.cursorStageReturned->aggregate(*snapshot.cursorStageReturned);
    }
    queryExecEntryToUpdate.bytesRead.aggregate(snapshot.bytesRead);
    queryExecEntryToUpdate.readTimeMicros.aggregate(durationCount<Microseconds>(snapshot.readTime));

    queryExecEntryToUpdate.delinquentAcquisitions.aggregate(snapshot.delinquentAcquisitions);
    queryExecEntryToUpdate.totalAcquisitionDelinquencyMillis.aggregate(
        durationCount<Milliseconds>(snapshot.totalAcquisitionDelinquency));
    queryExecEntryToUpdate.maxAcquisitionDelinquencyMillis.aggregate(
        durationCount<Milliseconds>(snapshot.maxAcquisitionDelinquency));

    queryExecEntryToUpdate.totalTimeQueuedMicros.aggregate(
        durationCount<Microseconds>(snapshot.totalTimeQueued));
    queryExecEntryToUpdate.totalAdmissions.aggregate(snapshot.totalAdmissions);
    queryExecEntryToUpdate.wasLoadShed.aggregate(snapshot.wasLoadShed);
    queryExecEntryToUpdate.wasDeprioritized.aggregate(snapshot.wasDeprioritized);
    queryExecEntryToUpdate.wasMarkedNonDeprioritizable.aggregate(
        snapshot.wasMarkedNonDeprioritizable);

    // Store the number of interrupt checks per second as a rate, this can give us a better sense of
    // how often interrupts are being checked relative to the total execution time across multiple
    // query runs.
    auto secondCount = durationCount<Seconds>(snapshot.workingTime);
    auto numInterruptChecksPerSec =
        secondCount <= 0 ? 0 : snapshot.numInterruptChecks / (static_cast<double>(secondCount));
    queryExecEntryToUpdate.numInterruptChecksPerSec.aggregate(numInterruptChecksPerSec);
    const auto previousMaxInterruptDelinquency =
        Milliseconds{queryExecEntryToUpdate.overdueInterruptApproxMaxMillis.getMax()};
    queryExecEntryToUpdate.overdueInterruptApproxMaxMillis.aggregate(
        durationCount<Milliseconds>(snapshot.overdueInterruptApproxMax));
    if (shouldReplaceInterruptDelinquency(previousMaxInterruptDelinquency,
                                          queryExecEntryToUpdate.cpuTimeAtMaxInterruptDelinquency,
                                          snapshot.overdueInterruptApproxMax,
                                          snapshot.cpuTimeAtMaxInterruptDelinquency)) {
        queryExecEntryToUpdate.cpuTimeAtMaxInterruptDelinquency =
            snapshot.cpuTimeAtMaxInterruptDelinquency;
    }

    queryExecEntryToUpdate.peakTrackedMemBytes.aggregate(snapshot.peakTrackedMemBytes);
    queryExecEntryToUpdate.clusterPeakTrackedMemBytes.aggregate(
        snapshot.clusterPeakTrackedMemBytes);
}

void updateQueryPlannerStatistics(QueryPlannerEntry& queryPlannerEntryToUpdate,
                                  const QueryStatsSnapshot& snapshot) {
    queryPlannerEntryToUpdate.hasSortStage.aggregate(snapshot.hasSortStage);
    queryPlannerEntryToUpdate.usedDisk.aggregate(snapshot.usedDisk);
    queryPlannerEntryToUpdate.fromMultiPlanner.aggregate(snapshot.fromMultiPlanner);
    queryPlannerEntryToUpdate.fromPlanCache.aggregate(snapshot.fromPlanCache);
    const auto planningMicros = durationCount<Microseconds>(snapshot.planningTime);
    queryPlannerEntryToUpdate.planningTimeMicros.aggregate(planningMicros);
    if (snapshot.planSelectionStrategy) {
        queryPlannerEntryToUpdate
            .planSelectionStrategies[static_cast<size_t>(*snapshot.planSelectionStrategy)]
            .aggregate(planningMicros, durationCount<Microseconds>(snapshot.queryExec));
    }
    queryPlannerEntryToUpdate.costBasedRankerStats.cardinalityEstimationMethods.aggregate(
        snapshot.cardinalityEstimationMethods);
    queryPlannerEntryToUpdate.costBasedRankerStats.nDocsSampled.aggregate(snapshot.nDocsSampled);
    queryPlannerEntryToUpdate.planShapeCounters.add(snapshot.planShapeCounts);
    if (snapshot.qErrorHistograms) {
        queryPlannerEntryToUpdate.costBasedRankerStats.qErrorHistograms.add(
            *snapshot.qErrorHistograms);
    }
}

void updateWriteStatistics(WritesEntry& writeEntryToUpdate, const QueryStatsSnapshot& snapshot) {
    writeEntryToUpdate.nMatched.aggregate(snapshot.nMatched);
    writeEntryToUpdate.nUpserted.aggregate(snapshot.nUpserted);
    writeEntryToUpdate.nModified.aggregate(snapshot.nModified);
    writeEntryToUpdate.nDeleted.aggregate(snapshot.nDeleted);
    writeEntryToUpdate.nInserted.aggregate(snapshot.nInserted);
    writeEntryToUpdate.nUpdateOps.aggregate(snapshot.nUpdateOps);
    writeEntryToUpdate.nDeleteOps.aggregate(snapshot.nDeleteOps);
    writeEntryToUpdate.nInsertOps.aggregate(snapshot.nInsertOps);
    writeEntryToUpdate.keysInserted.aggregate(snapshot.keysInserted);
    writeEntryToUpdate.keysDeleted.aggregate(snapshot.keysDeleted);
}

void updateStatistics(const QueryStatsStore::Partition& proofOfLock,
                      QueryStatsEntry& toUpdate,
                      const QueryStatsSnapshot& snapshot,
                      std::vector<std::unique_ptr<SupplementalStatsEntry>> supplementalStats) {
    toUpdate.latestSeenTimestamp = Date_t::now();

    // An errored execution only records its error code. Its metrics are dropped so they do not skew
    // the success metrics, e.g. a query that fails early would pull execution time down.
    if (snapshot.isErrored() && feature_flags::gFeatureFlagQueryStatsErrors.checkEnabled()) {
        toUpdate.recordErrorCode(snapshot.errorCode);
        return;
    }

    toUpdate.lastExecutionMicros = durationCount<Microseconds>(snapshot.queryExec);
    toUpdate.execCount++;
    toUpdate.workingTimeMillis.aggregate(durationCount<Milliseconds>(snapshot.workingTime));
    toUpdate.cpuNanos.aggregate(durationCount<Nanoseconds>(snapshot.cpuTime));
    toUpdate.totalExecMicros.aggregate(durationCount<Microseconds>(snapshot.queryExec));

    updateCursorStatistics(toUpdate.cursorStats, snapshot);
    updateQueryExecStatistics(toUpdate.queryExecStats, snapshot);
    updateQueryPlannerStatistics(toUpdate.queryPlannerStats, snapshot);
    updateWriteStatistics(toUpdate.writesStats, snapshot);

    for (auto& supplementalStatsEntry : supplementalStats) {
        toUpdate.addSupplementalStats(std::move(supplementalStatsEntry));
    }
}

void doInsertQueryStatsEntry(
    QueryStatsStore::Partition& proofOfLock,
    QueryStatsStore& queryStatsStore,
    boost::optional<size_t> storeKey,
    std::unique_ptr<Key> key,
    const QueryStatsSnapshot& snapshot,
    std::vector<std::unique_ptr<SupplementalStatsEntry>> supplementalMetrics,
    std::string userVisibleHash) {
    tassert(7315200,
            "key cannot be null when writing a new entry to the queryStats store",
            key != nullptr);

    size_t numEvicted = queryStatsStore.put(
        *storeKey, QueryStatsEntry(std::move(key), std::move(userVisibleHash)), proofOfLock);
    queryStatsEvictedMetric.increment(numEvicted);
    auto newEntry = proofOfLock->get(*storeKey);
    if (!newEntry.isOK()) {
        // This can happen if the budget is immediately exceeded. Specifically
        // if the there is not enough room for a single new entry if the number
        // of partitions is too high relative to the size.
        queryStatsStoreWriteErrorsMetric.increment();
        LOGV2_DEBUG(7560900,
                    0,
                    "Failed to store queryStats entry.",
                    "status"_attr = newEntry.getStatus(),
                    "storeKeyHash"_attr = storeKey);
        return;
    }

    return updateStatistics(
        proofOfLock, newEntry.getValue()->second, snapshot, std::move(supplementalMetrics));
}

/**
 * Inserts a new entry. The user-visible hash is computed and cached only when a secondary index is
 * maintained; otherwise it is left empty and the read path computes it lazily.
 */
void insertQueryStatsEntry(QueryStatsStore::Partition& proofOfLock,
                           QueryStatsStore& queryStatsStore,
                           bool hasSecondaryIndex,
                           boost::optional<size_t> storeKey,
                           std::unique_ptr<Key> key,
                           const QueryStatsSnapshot& snapshot,
                           std::vector<std::unique_ptr<SupplementalStatsEntry>> supplementalMetrics,
                           const BSONObj& representativeShapeKey) {
    doInsertQueryStatsEntry(proofOfLock,
                            queryStatsStore,
                            storeKey,
                            std::move(key),
                            snapshot,
                            std::move(supplementalMetrics),
                            hasSecondaryIndex ? computeUserVisibleHash(representativeShapeKey)
                                              : std::string{});
}

void registerRequestImpl(OperationContext* opCtx,
                         RateLimiter& rateLimiter,
                         const NamespaceString& collection,
                         const std::function<std::unique_ptr<Key>(void)>& makeKey,
                         OpDebug::QueryStatsInfo& queryStatsInfo) {
    if (!isQueryStatsStoreEnabled(opCtx->getServiceContext())) {
        LOGV2_DEBUG(8473000, 5, "not collecting query stats for this request since it is disabled");
        return;
    }

    // Queries against metadata collections should never appear in queryStats data.
    if (collection.isFLE2StateCollection()) {
        return;
    }

    // Don't record queries from internal clients if the feature flag is disabled.
    if (!feature_flags::gFeatureFlagQueryStatsForInternalClients.isEnabled() &&
        opCtx->getClient()->isInternalClient()) {
        LOGV2_DEBUG(11434101,
                    5,
                    "not collecting query stats for this internal request",
                    "collection"_attr = collection);
        return;
    }

    if (queryStatsInfo.disableForSubqueryExecution) {
        LOGV2_DEBUG(
            9219800,
            4,
            "Query stats disabled for subquery execution. We expect this is a query on a view");
        return;
    }

    // The rate limiter makes the sampling decision, honoring a per-query sampling-rate override
    // (via query settings) over the cluster-wide rate limiter when one applies.
    if (const CollectDecision decision = rateLimiter.handle(opCtx);
        decision != CollectDecision::kCollected) {
        if (decision == CollectDecision::kRateLimited) {
            queryStatsRateLimitedRequestsMetric.increment();
            LOGV2_DEBUG(8473002,
                        5,
                        "rate limited this request",
                        "samplingRate"_attr = rateLimiter.getSamplingRate(),
                        "totalLimited"_attr = queryStatsRateLimitedRequestsMetric.get());
        } else if (decision == CollectDecision::kDisabled) {
            LOGV2_DEBUG(8473001,
                        5,
                        "sampling rate is <= 0, skipping this request",
                        "samplingRate"_attr = rateLimiter.getSamplingRate());
        }
        queryStatsInfo.disableForSubqueryExecution = true;
        return;
    }

    if (queryStatsInfo.key) {
        // A find() or distinct() request may have already registered the shapifier. Ie, it's
        // a find or distinct command over a non-physical collection, eg view, which is
        // implemented by generating an agg pipeline.
        LOGV2_DEBUG(7198700,
                    2,
                    "Query stats request shapifier already registered",
                    "collection"_attr = collection);
        return;
    }

    // There are a few cases where a query shape can be larger than the original query. For example,
    // {$exists: false} in the input query serializes to {$not: {$exists: true}. In rare cases where
    // an input query has thousands of clauses, the cumulative bloat that shapification adds results
    // in a BSON object that exceeds the 16 MB memory limit. In these cases, we want to exclude the
    // original query from queryStats metrics collection and let it execute normally.
    try {
        queryStatsInfo.key = makeKey();
        if (!queryStatsInfo.key) {
            return;
        }
        if (queryStatsInfo.key->size() > static_cast<size_t>(BSONObjMaxUserSize)) {
            queryStatsStoreWriteErrorsMetric.increment();
            LOGV2_DEBUG(13146600,
                        2,
                        "Query Stats shapification has exceeded the memory limit. Metrics will not "
                        "be collected");
            queryStatsInfo.key = nullptr;
            return;
        }
        queryStatsInfo.keyHash = absl::HashOf(*queryStatsInfo.key);
        // Tell the query's q-error sink that another publication now exists. Counted here, the
        // one place every command registers a key, rather than at the places that publish, so
        // that a command path which registers more than one key cannot be overlooked. Counted
        // unconditionally, not behind the q-error feature check, so that a flag flip between
        // this point and planning cannot leave a recorder contributing to a sink that believes
        // it has no publisher.
        QErrorHistogramSink::get(opCtx).onQueryStatsKeyRegistered();
        if (MONGO_unlikely(queryStatsFailToSerializeKey.shouldFail())) {
            uasserted(ErrorCodes::FailPointEnabled,
                      "queryStatsFailToSerializeKey fail point is enabled");
        }
    } catch (const DBException& ex) {
        queryStatsStoreWriteErrorsMetric.increment();

        const auto status = ex.toStatus();
        if (status.code() == ErrorCodes::BSONObjectTooLarge) {
            LOGV2_DEBUG(7979400,
                        2,
                        "Query Stats shapification has exceeded the MB memory limit. Metrics will "
                        "not be collected");
            return;
        }

        const auto& cmdObj = CurOp::get(opCtx)->opDescription();
        LOGV2_DEBUG(9423100,
                    2,
                    "Error encountered when creating the Query Stats store key. Metrics will not "
                    "be collected for this command",
                    "status"_attr = status,
                    "command"_attr = redact(cmdObj));
        if (kDebugBuild || internalQueryStatsErrorsAreCommandFatal.load()) {
            // uassert rather than tassert so that we avoid creating fatal failures on queries that
            // were going to fail anyway, but trigger the error here first. A query that ONLY fails
            // when query stats is enabled will still be surfaced by the uassert.
            // Note that in the former case, these queries will fail with a different error code
            // than they would have otherwise. Since this block is only applicable in test
            // environments, this is fine. We make this tradeoff because it is desirable to have
            // real bugs clearly surfaced as query stats issues.
            // Finally, note that jstestfuzz looks for this error code in particular and can surface
            // novel instances of this failure to us, but allow some known hard-to-fix cases to
            // pass.
            uasserted(Status{QueryStatsFailedToRecordInfo(
                                 cmdObj, status, getBuildInfoVersionOnly().getVersion()),
                             "Failed to create query stats store key"});
        }
    }
}

}  // namespace

Status validateQueryStatsKeyBson(const BSONObj& keyBson) {
    if constexpr (kDebugBuild) {
        // Only terminate the process when the serializer produced a malformed key. Ignore depth
        // overflows due to deeply nested user queries as those will be rejected below.
        auto status = validateBSON(keyBson);
        invariant(status.isOK() || status.code() == ErrorCodes::Overflow, status.toString());
    }

    if (auto status = keyBson.validateBSONObjSize(BSONObjMaxUserSize)
                          .addContext("Query stats key exceeds maximum BSON size");
        !status.isOK()) {
        return status;
    }

    // validateBSONDepthForUserStorage enforces the user-storage depth limit, leaving enough buffer
    // for server-added nesting when embedding 'keyBson' in a command reply.
    return validateBSONDepthForUserStorage(keyBson).addContext(
        "Query stats key is too deeply nested");
}

void QueryStatsStoreInsertionEvictionListener::onInsert(const std::size_t& storeKey,
                                                        const QueryStatsEntry& entry,
                                                        size_t estimatedSize) {
    queryStatsStoreSizeEstimateBytesMetric.increment(estimatedSize);
    queryStatsStoreSizeMetric.increment();
    if (_index) {
        _index->_insert(entry.userVisibleHash, storeKey);
    }
}

void QueryStatsStoreInsertionEvictionListener::onEvict(const std::size_t& storeKey,
                                                       const QueryStatsEntry& entry,
                                                       size_t estimatedSize) {
    queryStatsStoreSizeEstimateBytesMetric.decrement(estimatedSize);
    queryStatsStoreSizeMetric.decrement();
    if (_index) {
        _index->_erase(entry.userVisibleHash, storeKey);
    }
}

void QueryStatsStoreInsertionEvictionListener::onClear(size_t estimatedSize) {
    // onClear clears one store partition, which has no matching index partition (because both store
    // and index partition on different values), so index erasure is left to onEvict.
    queryStatsStoreSizeEstimateBytesMetric.decrement(estimatedSize);
    queryStatsStoreSizeMetric.setToZero();
}

std::deque<KeyHashLocation> QueryStatsStoreManager::findStoreKeysByUserHash(
    const std::vector<std::string>& userVisibleHashes) {
    std::deque<KeyHashLocation> locations;
    absl::flat_hash_set<std::size_t> seenStoreKeys;
    for (const auto& userVisibleHash : userVisibleHashes) {
        auto storeKeys = _keyHashIndex._lookup(userVisibleHash);
        if (!storeKeys) {
            // The store holds no entry with this user-visible hash (every live entry is indexed).
            continue;
        }
        // A store key is reported once even if several requested hashes resolve to it.
        for (auto storeKey : *storeKeys) {
            if (seenStoreKeys.insert(storeKey).second) {
                locations.emplace_back(_queryStatsStore->partitionOf(storeKey), storeKey);
            }
        }
    }
    return locations;
}

BSONObj computeRepresentativeShapeKey(OperationContext* opCtx, const Key& key) {
    return key.toBson(opCtx,
                      query_shape::SerializationOptions::kRepresentativeQueryShapeSerializeOptions,
                      SerializationContext::stateDefault());
}

// SHA256 is more stable across platforms and versions than the quicker 'absl::HashOf', so the
// user-visible hash is the SHA256 of the representative shape.
std::string computeUserVisibleHash(const BSONObj& representativeShapeKey) {
    return SHA256Block::computeHash((const uint8_t*)representativeShapeKey.objdata(),
                                    representativeShapeKey.objsize())
        .toString();
}

std::string computeUserVisibleHash(OperationContext* opCtx, const Key& key) {
    return computeUserVisibleHash(computeRepresentativeShapeKey(opCtx, key));
}

void registerRequest(OperationContext* opCtx,
                     const NamespaceString& collection,
                     const std::function<std::unique_ptr<Key>(void)>& makeKey) {
    auto& opDebug = CurOp::get(opCtx)->debug();
    RateLimiter& rateLimiter = QueryStatsStoreManager::getRateLimiter(opCtx->getServiceContext());
    registerRequestImpl(opCtx, rateLimiter, collection, makeKey, opDebug.getQueryStatsInfo());
}

void registerWriteRequest(OperationContext* opCtx,
                          const NamespaceString& collection,
                          const std::function<std::unique_ptr<Key>(void)>& makeKey) {
    RateLimiter& rateLimiter =
        QueryStatsStoreManager::getWriteCmdRateLimiter(opCtx->getServiceContext());
    auto& opDebug = CurOp::get(opCtx)->debug();
    // TODO(SERVER-134995): wire the write limiter's sampling-rate knob (via
    // 'setSamplingRateKnob') once write commands are query-settings-eligible; its
    // handle(opCtx) will then honor per-query overrides with no further changes here.
    registerRequestImpl(opCtx, rateLimiter, collection, makeKey, opDebug.getQueryStatsInfo());
}

void registerWriteRequest(OperationContext* opCtx,
                          const NamespaceString& collection,
                          size_t writeOpIndex,
                          const std::function<std::unique_ptr<Key>(void)>& makeKey) {
    RateLimiter& rateLimiter =
        QueryStatsStoreManager::getWriteCmdRateLimiter(opCtx->getServiceContext());
    OpDebug::QueryStatsInfo queryStatsInfo;
    registerRequestImpl(opCtx, rateLimiter, collection, makeKey, queryStatsInfo);
    // Create and set queryStatsInfo if it is not empty.
    if (queryStatsInfo.key != nullptr || queryStatsInfo.keyHash != boost::none) {
        CurOp::get(opCtx)->debug().setQueryStatsInfoAtOpIndex(writeOpIndex,
                                                              std::move(queryStatsInfo));
    }
}

bool shouldRequestRemoteMetrics(const OpDebug::QueryStatsInfo& queryStatsInfo) {
    // If the key is non-null, we expect that query stats should be collected at this level of
    // execution. If the keyHash is non-null, then we expect we should forward remote query stats
    // metrics to a higher level of execution, such as running an aggregation for a view, or there
    // are multiple cursors open in a single operation context, such as in $search.
    return queryStatsInfo.metricsRequested || queryStatsInfo.key != nullptr ||
        queryStatsInfo.keyHash != boost::none;
}

bool shouldRequestRemoteMetrics(const OpDebug& opDebug) {
    return shouldRequestRemoteMetrics(opDebug.getQueryStatsInfo());
}

bool shouldRequestRemoteMetrics(const OpDebug& opDebug, size_t opIndex) {
    return opDebug.hasQueryStatsInfo(opIndex) &&
        shouldRequestRemoteMetrics(opDebug.getQueryStatsInfo(opIndex));
}

QueryStatsStore& getQueryStatsStore(OperationContext* opCtx) {
    uassert(6579000,
            "The query stats cache size is not greater than 0 bytes",
            isQueryStatsStoreEnabled(opCtx->getServiceContext()));
    return QueryStatsStoreManager::get(opCtx->getServiceContext())->getQueryStatsStore();
}

QueryStatsSnapshot captureMetrics(const OperationContext* opCtx,
                                  int64_t firstResponseExecutionTime,
                                  const OpDebug::AdditiveMetrics& metrics,
                                  boost::optional<QErrorHistograms> qErrorHistograms) {
    const auto cpuTime = metrics.cpuNanos.value_or(Nanoseconds{-1});
    QueryStatsSnapshot snapshot{
        .queryExec = metrics.executionTime.value_or(Microseconds{0}),
        .firstResponseExec = Microseconds{firstResponseExecutionTime},
        .docsReturned = static_cast<uint64_t>(metrics.nreturned.value_or(0)),
        .keysExamined = static_cast<uint64_t>(metrics.keysExamined.value_or(0)),
        .docsExamined = static_cast<uint64_t>(metrics.docsExamined.value_or(0)),
        .cursorStageReturned = metrics.cursorStageReturned.map(
            [](long long value) { return static_cast<uint64_t>(value); }),
        .bytesRead = static_cast<uint64_t>(metrics.bytesRead.value_or(0)),
        .readTime = metrics.readingTime.value_or(Microseconds{0}),
        .workingTime = metrics.clusterWorkingTime.value_or(Milliseconds{0}),
        .cpuTime = cpuTime >= Nanoseconds{0} ? cpuTime : Nanoseconds{-1},
        .delinquentAcquisitions = metrics.delinquentAcquisitions.value_or(0),
        .totalAcquisitionDelinquency =
            metrics.totalAcquisitionDelinquency.value_or(Milliseconds{0}),
        .maxAcquisitionDelinquency = metrics.maxAcquisitionDelinquency.value_or(Milliseconds{0}),
        .numInterruptChecks = metrics.numInterruptChecks.value_or(0),
        .overdueInterruptApproxMax = metrics.overdueInterruptApproxMax.value_or(Milliseconds{0}),
        .cpuTimeAtMaxInterruptDelinquency = metrics.cpuTimeAtMaxInterruptDelinquency,
        .hasSortStage = metrics.hasSortStage,
        .usedDisk = metrics.usedDisk,
        .fromMultiPlanner = metrics.fromMultiPlanner,
        .fromPlanCache = metrics.fromPlanCache.value_or(false),
        .planningTime = metrics.planningTime.value_or(Microseconds{0}),
        .planSelectionStrategy = metrics.planSelectionStrategy,
        .cardinalityEstimationMethods = metrics.cardinalityEstimationMethods,
        .nDocsSampled = static_cast<uint64_t>(metrics.nDocsSampled.value_or(0)),
        .planShapeCounts = metrics.planShapeCounts,
        .qErrorHistograms = std::move(qErrorHistograms),
        .nMatched = static_cast<uint64_t>(metrics.nMatched.value_or(0)),
        .nUpserted = static_cast<uint64_t>(metrics.nUpserted.value_or(0)),
        .nModified = static_cast<uint64_t>(metrics.nModified.value_or(0)),
        .nDeleted = static_cast<uint64_t>(metrics.ndeleted.value_or(0)),
        .nInserted = static_cast<uint64_t>(metrics.ninserted.value_or(0)),
        .nUpdateOps = static_cast<uint64_t>(metrics.nUpdateOps.value_or(0)),
        .nDeleteOps = static_cast<uint64_t>(metrics.nDeleteOps.value_or(0)),
        .nInsertOps = static_cast<uint64_t>(metrics.nInsertOps.value_or(0)),
        .keysInserted = static_cast<uint64_t>(metrics.keysInserted.value_or(0)),
        .keysDeleted = static_cast<uint64_t>(metrics.keysDeleted.value_or(0)),
        .totalTimeQueued = metrics.totalTimeQueuedMicros.value_or(Microseconds{0}),
        .totalAdmissions = static_cast<uint64_t>(metrics.totalAdmissions.value_or(0)),
        .wasLoadShed = metrics.wasLoadShed.value_or(false),
        .wasDeprioritized = metrics.wasDeprioritized.value_or(false),
        .wasMarkedNonDeprioritizable = metrics.wasMarkedNonDeprioritizable.value_or(false),
        .peakTrackedMemBytes = metrics.peakTrackedMemBytes.value_or(0),
        .clusterPeakTrackedMemBytes = metrics.clusterPeakTrackedMemBytes.value_or(0)};

    return snapshot;
}

namespace {

/**
 * Serializes 'key's representative shape, or returns boost::none when it cannot be serialized or
 * fails BSON validation. Such a key can be neither indexed nor emitted by $queryStats, so the
 * caller should not store it.
 */
boost::optional<BSONObj> tryToComputeRepresentativeShapeKey(OperationContext* opCtx,
                                                            const Key& key,
                                                            boost::optional<size_t> storeKey) {
    try {
        auto representativeShapeKey = computeRepresentativeShapeKey(opCtx, key);
        // A key that fails validation (too large or too deeply nested) cannot be wrapped in a
        // $queryStats reply, so skip storing it rather than dropping it on every read.
        if (auto status = validateQueryStatsKeyBson(representativeShapeKey); !status.isOK()) {
            queryStatsStoreWriteErrorsMetric.increment();
            LOGV2_DEBUG(13691700,
                        2,
                        "Query stats key failed BSON validation. Skipping it.",
                        "status"_attr = status,
                        "storeKeyHash"_attr = storeKey);
            return boost::none;
        }
        return representativeShapeKey;
    } catch (const DBException& ex) {
        queryStatsStoreWriteErrorsMetric.increment();
        LOGV2_DEBUG(13519100,
                    2,
                    "Failed to serialize the query stats key. Skipping it.",
                    "error"_attr = ex,
                    "storeKeyHash"_attr = storeKey);
        return boost::none;
    }
}

}  // namespace

void writeQueryStats(OperationContext* opCtx,
                     boost::optional<size_t> storeKey,
                     std::unique_ptr<Key> key,
                     const QueryStatsSnapshot& snapshot,
                     std::vector<std::unique_ptr<SupplementalStatsEntry>> supplementalMetrics,
                     bool isChangeStreamQuery) {
    // Generally we expect a 'key' to write query stats. However, for a change stream query, we
    // expect it has no 'key' after its first writeQueryStats(), but it must have a 'storeKey' for
    // its entry to be updated.
    if (!key && !(isChangeStreamQuery && storeKey)) {
        return;
    }

    // It's possible that query stats was enabled in registerRequest but has been disabled since
    // (e.g., by setting the store size to 0). Rather than calling getQueryStatsStore (which would
    // trigger a uassert if query stats is disabled), we return and log a message if query stats is
    // disabled, and otherwise grab the query stats store directly.
    if (!isQueryStatsStoreEnabled(opCtx->getServiceContext())) {
        LOGV2_DEBUG(8456700,
                    2,
                    "Query stats was enabled when the command started but is now disabled. "
                    "Metrics will not be collected.",
                    "storeKeyHash"_attr = storeKey);
        return;
    }
    auto& manager = *QueryStatsStoreManager::get(opCtx->getServiceContext());
    auto&& queryStatsStore = manager.getQueryStatsStore();
    if (key) {
        dassert(absl::HashOf(*key) == storeKey,
                "Expecting query stats key to hash to the given hash. Is the OpCtx state being "
                "incorrectly re-used?");
    }
    {
        // Look up the existing entry while holding its partition lock, but release the lock before
        // the userVisibleHash computation below. Return early if entry was found and updated.
        auto&& [statusWithMetrics, partitionLock] = queryStatsStore.getWithPartitionLock(*storeKey);
        if (statusWithMetrics.isOK()) {
            updateStatistics(partitionLock,
                             *statusWithMetrics.getValue(),
                             snapshot,
                             std::move(supplementalMetrics));
            return;
        }
    }

    // It is possible a cursor that lives forever has no key associated with it and its entry may
    // have been evicted. With no key there is nothing to rebuild it from, so the error is lost too.
    if (isChangeStreamQuery && !key) {
        return;
    }

    // Serialize the key's representative shape.
    auto representativeShapeKey = tryToComputeRepresentativeShapeKey(opCtx, *key, storeKey);
    if (!representativeShapeKey) {
        return;
    }

    // Re-acquire the partition lock and re-check whether an entry exists. Another writer may have
    // inserted an entry while the partition lock was briefly released.
    auto&& [statusWithMetrics, partitionLock] = queryStatsStore.getWithPartitionLock(*storeKey);
    if (statusWithMetrics.isOK()) {
        // Another writer created the entry after our first miss.
        updateStatistics(
            partitionLock, *statusWithMetrics.getValue(), snapshot, std::move(supplementalMetrics));
        return;
    }

    // Otherwise we still didn't find an existing entry. Try to create one.
    return insertQueryStatsEntry(partitionLock,
                                 queryStatsStore,
                                 manager.hasSecondaryIndex(),
                                 storeKey,
                                 std::move(key),
                                 snapshot,
                                 std::move(supplementalMetrics),
                                 *representativeShapeKey);
}

void writeQueryStatsOnCursorDisposeOrKill(
    OperationContext* opCtx,
    boost::optional<size_t> storeKey,
    std::unique_ptr<Key> key,
    bool isChangeStreamQuery,
    boost::optional<Microseconds> firstResponseExecutionTime,
    OpDebug::AdditiveMetrics metrics,
    ErrorCodes::Error errorCode,
    std::vector<std::unique_ptr<SupplementalStatsEntry>> supplementalMetrics,
    boost::optional<QErrorHistograms> qErrorHistograms) {
    // It is discouraged but technically possible for a user to enable queryStats on the mongods of
    // a replica set. In this case, a cursor will be created for each mongod. However, the
    // queryStatsKey is behind a unique_ptr on CurOp. The ClientCursor constructor std::moves the
    // queryStatsKey so it uniquely owns it (and also makes the queryStatsKey on CurOp now a
    // nullptr) and copies over the queryStatsKeyHash as the latter is a cheap copy.
    // In the case of sharded $search, two cursors will be created per mongod. In this way,
    // two cursors are part of the same thread/operation, and therefore share a OpCtx/CurOp/OpDebug.
    // The first cursor that is created will own the queryStatsKey and have a copy of the
    // queryStatsKeyHash. On the other hand, the second one will only have a copy of the hash since
    // the queryStatsKey will be null on CurOp from being std::move'd in the first cursor
    // construction call. To not trip the tassert in writeQueryStats and because all cursors are
    // guaranteed to have a copy of the hash, we check that the cursor has a key
    if (key && opCtx) {
        auto snapshot = query_stats::captureMetrics(
            opCtx,
            query_stats::microsecondsToUint64(firstResponseExecutionTime),
            metrics,
            std::move(qErrorHistograms));

        snapshot.errorCode = errorCode;

        query_stats::writeQueryStats(
            opCtx, storeKey, std::move(key), snapshot, std::move(supplementalMetrics));
    } else if (isChangeStreamQuery && opCtx) {
        // Since we already recorded information about the possible getMores associated with a
        // cursor that never ends, the only information left to record is about the kill/dispose
        // cursor operation. This operation is not timed and does not have any metrics associated
        // with it.
        auto snapshot = query_stats::captureMetrics(
            opCtx, query_stats::microsecondsToUint64(boost::none), OpDebug::AdditiveMetrics());

        snapshot.errorCode = errorCode;

        query_stats::writeQueryStats(opCtx, storeKey, nullptr, snapshot, {}, isChangeStreamQuery);
    }
}

}  // namespace mongo::query_stats
