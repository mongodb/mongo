// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0


#include "mongo/db/index_builds/multi_index_block.h"

#include "mongo/base/error_codes.h"
#include "mongo/bson/bsonelement.h"
#include "mongo/bson/simple_bsonelement_comparator.h"
#include "mongo/bson/timestamp.h"
#include "mongo/db/client.h"
#include "mongo/db/collection_crud/container_write.h"
#include "mongo/db/curop.h"
#include "mongo/db/exec/matcher/matcher.h"
#include "mongo/db/feature_flag.h"
#include "mongo/db/index/index_access_method.h"
#include "mongo/db/index/multikey_paths.h"
#include "mongo/db/index_builds/index_builds_common.h"
#include "mongo/db/index_builds/multi_index_block_gen.h"
#include "mongo/db/index_builds/primary_driven/util.h"
#include "mongo/db/index_builds/primary_driven_index_build_knobs_gen.h"
#include "mongo/db/multi_key_path_tracker.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/op_observer/op_observer.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/query/collection_query_info.h"
#include "mongo/db/query/get_executor.h"
#include "mongo/db/query/plan_cache/join_plan_cache.h"
#include "mongo/db/query/plan_executor.h"
#include "mongo/db/query/plan_yield_policy.h"
#include "mongo/db/repl/replication_coordinator.h"
#include "mongo/db/server_feature_flags_gen.h"
#include "mongo/db/service_context.h"
#include "mongo/db/shard_role/lock_manager/d_concurrency.h"
#include "mongo/db/shard_role/lock_manager/exception_util.h"
#include "mongo/db/shard_role/lock_manager/lock_manager_defs.h"
#include "mongo/db/shard_role/shard_catalog/allow_read_from_latest_on_secondary.h"
#include "mongo/db/shard_role/shard_catalog/collection_catalog.h"
#include "mongo/db/shard_role/shard_catalog/collection_yield_restore.h"
#include "mongo/db/shard_role/shard_catalog/index_descriptor.h"
#include "mongo/db/shard_role/transaction_resources.h"
#include "mongo/db/sorter/container_based_spiller.h"
#include "mongo/db/sorter/file.h"
#include "mongo/db/sorter/file_based_spiller.h"
#include "mongo/db/storage/container.h"
#include "mongo/db/storage/ident.h"
#include "mongo/db/storage/key_format.h"
#include "mongo/db/storage/key_string/key_string.h"
#include "mongo/db/storage/lazy_record_store.h"
#include "mongo/db/storage/record_store.h"
#include "mongo/db/storage/storage_engine.h"
#include "mongo/db/storage/storage_parameters_gen.h"
#include "mongo/db/storage/write_unit_of_work.h"
#include "mongo/db/throttle_cursor.h"
#include "mongo/db/timeseries/timeseries_constants.h"
#include "mongo/db/timeseries/timeseries_gen.h"
#include "mongo/db/timeseries/timeseries_index_schema_conversion_functions.h"
#include "mongo/logv2/log.h"
#include "mongo/otel/metrics/metric_unit.h"
#include "mongo/otel/metrics/metrics_counter.h"
#include "mongo/otel/metrics/metrics_service.h"
#include "mongo/platform/atomic.h"
#include "mongo/platform/compiler.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/concurrency/with_lock.h"
#include "mongo/util/decorable.h"
#include "mongo/util/duration.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/log_and_backoff.h"
#include "mongo/util/processinfo.h"
#include "mongo/util/progress_meter.h"
#include "mongo/util/scopeguard.h"
#include "mongo/util/str.h"
#include "mongo/util/timer.h"
#include "mongo/util/uuid.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <string>
#include <string_view>
#include <utility>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kIndex

namespace mongo {

MONGO_FAIL_POINT_DEFINE(hangAfterSettingUpIndexBuild);
MONGO_FAIL_POINT_DEFINE(hangAfterSettingUpIndexBuildUnlocked);
MONGO_FAIL_POINT_DEFINE(hangAfterStartingIndexBuild);
MONGO_FAIL_POINT_DEFINE(hangAfterStartingIndexBuildUnlocked);
MONGO_FAIL_POINT_DEFINE(hangIndexBuildDuringCollectionScanPhaseBeforeInsertion);
MONGO_FAIL_POINT_DEFINE(hangIndexBuildDuringCollectionScanPhaseAfterInsertion);
MONGO_FAIL_POINT_DEFINE(hangDuringIndexBuildBulkLoadYield);
MONGO_FAIL_POINT_DEFINE(hangDuringIndexBuildBulkLoadYieldSecond);
MONGO_FAIL_POINT_DEFINE(hangAfterIndexBuildSpillBeforeStatePersisted);
MONGO_FAIL_POINT_DEFINE(hangDuringIndexBuildSpillYield);

namespace {

auto& docsScannedCounter = otel::metrics::MetricsService::instance().createInt64Counter(
    otel::metrics::MetricNames::kIndexBuildDocsScanned,
    "Total number of documents scanned during collection scan",
    otel::metrics::MetricUnit::kOperations,
    otel::metrics::CounterOptions{
        .serverStatusOptions = otel::metrics::ServerStatusOptions{
            .dottedPath = "indexBuilds.docsScanned", .role = ClusterRole::None}});

auto& bytesScannedCounter = otel::metrics::MetricsService::instance().createInt64Counter(
    otel::metrics::MetricNames::kIndexBuildBytesScanned,
    "Total number of document bytes scanned during collection scan",
    otel::metrics::MetricUnit::kBytes,
    otel::metrics::CounterOptions{
        .serverStatusOptions = otel::metrics::ServerStatusOptions{
            .dottedPath = "indexBuilds.bytesScanned", .role = ClusterRole::None}});

constexpr int32_t kMetricUpdateIntervalDocCount = 1000;

constexpr double kBytesPerMegabyte = 1024 * 1024;

// Splits a total index build memory limit across 'numIndexSpecs' index builds.
size_t splitPerIndexBuild(size_t totalBytes, size_t numIndexSpecs) {
    return numIndexSpecs == 0 ? 0 : totalBytes / numIndexSpecs;
}

// Computes the per-index limit, logging the parsed total when it is read from the server
// parameter. Only called at init, where per-call logging records the build's starting memory
// configuration.
size_t getEachIndexBuildMaxMemoryUsageBytes(boost::optional<size_t> maxMemoryUsageBytes,
                                            size_t numIndexSpecs) {
    if (maxMemoryUsageBytes.has_value()) {
        return splitPerIndexBuild(maxMemoryUsageBytes.get(), numIndexSpecs);
    }

    auto limit = index_builds::computeTotalMaxMemoryUsage();
    if (limit.memUsageLimit < 1) {
        if (limit.clampedToMinimum) {
            LOGV2_WARNING(
                10448902,
                "maxIndexBuildMemoryUsageMegabytes computed value beneath minimum, setting to 50 "
                "MB");
        }
        LOGV2(10448901,
              "maxIndexBuildMemoryUsageMegabytes parsed as percentage-based value",
              "percentLimit"_attr = limit.memUsageLimit,
              "memorySizeMB"_attr = limit.memSizeMB,
              "limitBytes"_attr = limit.limitBytes);
    } else {
        LOGV2(10448900,
              "maxIndexBuildMemoryUsageMegabytes parsed as byte-based value",
              "limitBytes"_attr = limit.limitBytes);
    }
    return splitPerIndexBuild(limit.limitBytes, numIndexSpecs);
}

// Returns a source of the per-index sorter memory limit, re-read at each spill boundary. An
// explicit 'maxMemoryUsageBytes' stays fixed; otherwise the current value of the
// 'maxIndexBuildMemoryUsageMegabytes' server parameter is used.
std::function<size_t()> makeEachIndexBuildMaxMemoryUsageBytesSource(
    boost::optional<size_t> maxMemoryUsageBytes, size_t numIndexSpecs) {
    return [maxMemoryUsageBytes, numIndexSpecs] {
        // The source is only invoked when a sorter exists, which implies at least one index spec.
        // 'splitPerIndexBuild' itself keeps a zero guard because the init-time logging path calls
        // it before any index spec is known.
        invariant(numIndexSpecs > 0);
        size_t maxTotalIndexBuildMemoryBytes = maxMemoryUsageBytes.has_value()
            ? maxMemoryUsageBytes.get()
            : index_builds::computeTotalMaxMemoryUsage().limitBytes;
        return splitPerIndexBuild(maxTotalIndexBuildMemoryBytes, numIndexSpecs);
    };
}

auto makeOnSuppressedErrorFn(const CollectionPtr& coll,
                             const std::function<void()>& saveCursorBeforeWrite,
                             const std::function<void()>& restoreCursorAfterWrite) {

    return [&](OperationContext* opCtx,
               const IndexCatalogEntry* entry,
               Status status,
               const BSONObj& obj,
               const boost::optional<RecordId>& loc) {
        invariant(loc.has_value());

        // If a key generation error was suppressed, record the document as "skipped" so the
        // index builder can retry at a point when data is consistent.
        if (auto interceptor = entry->indexBuildInterceptor()) {
            LOGV2_DEBUG(20684,
                        1,
                        "Recording suppressed key generation error to retry later"
                        "{error} on {loc}: {obj}",
                        "error"_attr = status,
                        "loc"_attr = loc.value(),
                        "obj"_attr = redact(obj));

            // Save and restore the cursor around the write in case it throws a WCE
            // internally and causes the cursor to be unpositioned.

            saveCursorBeforeWrite();
            interceptor->getSkippedRecordTracker().record(opCtx, coll, loc.value());
            restoreCursorAfterWrite();
        }
    };
}

bool shouldRelaxConstraints(OperationContext* opCtx, const CollectionPtr& collection) {
    invariant(shard_role_details::getLocker(opCtx)->isRSTLLocked() ||
              gFeatureFlagIntentRegistration.isEnabled());
    const auto replCoord = repl::ReplicationCoordinator::get(opCtx);
    bool isPrimary = replCoord->canAcceptWritesFor(opCtx, collection->ns());

    // Primaries do not need to suppress key generation errors other than duplicate key. The error
    // should be surfaced and cause immediate abort of the index build.

    // This is true because primaries are guaranteed to have a consistent view of data. To receive a
    // transient error on a primary node, the user would have to correct any poorly-formed documents
    // while the index build is in progress. As this requires good timing and would likely not be
    // intentional by the user, we try to fail early.

    // Initial syncing nodes, however, can experience false-positive transient errors, so they must
    // suppress errors. Secondaries, on the other hand, rely on the primary's decision to commit or
    // abort the index build, so we suppress errors there as well, but it is not required. If a
    // secondary ever becomes primary, it must retry any previously-skipped documents before
    // committing.
    return !isPrimary;
}

/**
 * Returns a throttle that paces the container writes the collection scan phase of a primary-driven
 * index build generates. When the sorter's in-memory batch fills up it spills the batch into the
 * index build's container, and on disaggregated storage those writes are replicated, so they
 * contend with the foreground workload. This does not pace how fast documents are read, only how
 * fast their keys are written out.
 *
 * A spill is written as a sequence of chunks bounded by
 * 'primaryDrivenIndexBuildSorterInsertionBatchBytes', and the throttle is charged once per chunk
 * from the spiller's onChunkWritten callback. Charging per chunk rather than per spill is what
 * makes this a rate limit rather than an average-throughput limit: a chunk is the largest run of
 * container writes that can be issued back-to-back before the throttle gets to interpose a wait.
 * Charging is against the build as a whole rather than against each index, since the container
 * writes of all indexes being built land on the same storage.
 */
DataThrottle makeScanContainerWriteThrottle(OperationContext* opCtx) {
    return DataThrottle{
        opCtx->fastClockSource().now().toMillisSinceEpoch(), [] {
            return index_builds::primary_driven::scanPhaseContainerWriteMBperSec.load();
        }};
}


/**
 * Returns a throttle that paces the container writes in the bulk load phase of a primary-driven
 * index build.
 */
DataThrottle makeBulkLoadContainerWriteThrottle(OperationContext* opCtx) {
    return DataThrottle(opCtx->fastClockSource().now().toMillisSinceEpoch(), [] {
        return index_builds::primary_driven::bulkLoadPhaseContainerWriteMBperSec.load();
    });
}

std::shared_ptr<sorter::Spiller<key_string::Value, mongo::NullValue, BtreeExternalSortComparison>>
makeSpiller(OperationContext* opCtx,
            const IndexCatalogEntry* entry,
            const boost::optional<IndexStateInfo>& stateInfo,
            SorterFileStats& fileStats,
            SorterContainerStats& containerStats,
            const DatabaseName& dbName,
            ContainerWriteBehavior containerWriteBehavior,
            std::unique_ptr<sorter::SpillCallbacks> callbacks) {
    if (containerWriteBehavior == ContainerWriteBehavior::kReplicate) {
        return stateInfo && stateInfo->getRanges() && !stateInfo->getRanges()->empty()
            ? std::make_shared<sorter::ContainerBasedSpiller<key_string::Value,
                                                             mongo::NullValue,
                                                             BtreeExternalSortComparison>>(
                  *opCtx,
                  *shard_role_details::getRecoveryUnit(opCtx),
                  entry->indexBuildInterceptor()->getSorterContainer(),
                  // Use the end of the last existing range as the starting key.
                  stateInfo->getRanges()->back().getEnd(),
                  containerStats,
                  dbName,
                  sorter::kLatestChecksumVersion,
                  std::move(callbacks),
                  primaryDrivenIndexBuildSorterInsertionBatchSize.load(),
                  primaryDrivenIndexBuildSorterInsertionBatchBytes.load(),
                  static_cast<int64_t>(indexBuildSpillingMinAvailableDiskSpaceBytes.load()))
            : std::make_shared<sorter::ContainerBasedSpiller<key_string::Value,
                                                             mongo::NullValue,
                                                             BtreeExternalSortComparison>>(
                  *opCtx,
                  *shard_role_details::getRecoveryUnit(opCtx),
                  entry->indexBuildInterceptor()->getSorterContainer(),
                  containerStats,
                  dbName,
                  sorter::kLatestChecksumVersion,
                  std::move(callbacks),
                  primaryDrivenIndexBuildSorterInsertionBatchSize.load(),
                  primaryDrivenIndexBuildSorterInsertionBatchBytes.load(),
                  static_cast<int64_t>(indexBuildSpillingMinAvailableDiskSpaceBytes.load()));
    }

    // The file-based spiller takes no callbacks: it writes to local scratch space, so there is
    // nothing for a caller to save/restore or to pace around.
    invariant(!callbacks);
    using FileBasedSpiller =
        sorter::FileBasedSpiller<key_string::Value, mongo::NullValue, BtreeExternalSortComparison>;
    boost::filesystem::path tmpPath = storageGlobalParams.dbpath + "/_tmp";
    auto fileName = stateInfo ? stateInfo->getStorageIdentifier() : boost::none;
    auto ranges = stateInfo ? stateInfo->getRanges() : boost::none;
    return fileName && ranges && !ranges->empty()
        ? std::make_shared<FileBasedSpiller>(
              std::make_shared<sorter::File>(tmpPath / std::string{*fileName}, &fileStats),
              tmpPath,
              dbName,
              sorter::kLatestChecksumVersion,
              static_cast<int64_t>(indexBuildSpillingMinAvailableDiskSpaceBytes.load()))
        : std::make_shared<FileBasedSpiller>(
              tmpPath,
              &fileStats,
              dbName,
              sorter::kLatestChecksumVersion,
              static_cast<int64_t>(indexBuildSpillingMinAvailableDiskSpaceBytes.load()));
}

}  // namespace

MultiIndexBlock::~MultiIndexBlock() {
    invariant(_buildIsCleanedUp);
}

MultiIndexBlock::OnCleanUpFn MultiIndexBlock::kNoopOnCleanUpFn = []() {
};

namespace index_builds {

TotalMemoryLimit computeTotalMaxMemoryUsage() {
    // Loaded once so that the init-path logs describe the same value as the returned limit, even
    // if the parameter is set concurrently.
    double memUsageLimit = maxIndexBuildMemoryUsageMegabytes.load();
    double memSizeMB = ProcessInfo::getMemSizeMB();

    if (memUsageLimit < 1) {
        double unclamped = memUsageLimit * memSizeMB * kBytesPerMegabyte;
        bool clampedToMinimum = unclamped < kMinIndexBuildMemSizeLimitBytes;
        size_t limitBytes = std::max(static_cast<size_t>(unclamped),
                                     static_cast<size_t>(kMinIndexBuildMemSizeLimitBytes));
        return {limitBytes, memUsageLimit, memSizeMB, clampedToMinimum};
    }

    // Clamped because converting a double outside of size_t's range to size_t is undefined.
    double maxLimitBytes = static_cast<double>(std::numeric_limits<size_t>::max()) / 2;
    size_t limitBytes =
        static_cast<size_t>(std::min(memUsageLimit * kBytesPerMegabyte, maxLimitBytes));
    return {limitBytes, memUsageLimit, memSizeMB, /*clampedToMinimum=*/false};
}

}  // namespace index_builds

void MultiIndexBlock::abortIndexBuild(OperationContext* opCtx,
                                      CollectionWriter& collection,
                                      OnCleanUpFn onCleanUp) noexcept {
    if (_collectionUUID) {
        // init() was previously called with a collection pointer, so ensure that the same
        // collection is being provided for clean up and the interface in not being abused.
        invariant(_collectionUUID.value() == collection->uuid());
    }

    if (_buildIsCleanedUp) {
        return;
    }

    auto nss = collection->ns();
    CollectionCatalog::get(opCtx)->invariantHasExclusiveAccessToCollection(opCtx, nss);

    while (true) {
        try {
            WriteUnitOfWork wunit(opCtx);
            // This cleans up all index builds. Because that may need to write, it is done inside of
            // a WUOW. Nothing inside this block can fail, and it is made fatal if it does.
            for (size_t i = 0; i < _indexes.size(); i++) {
                _indexes[i].block->fail(opCtx, collection.getWritableCollection(opCtx));
            }

            onCleanUp();

            shard_role_details::getRecoveryUnit(opCtx)->onCommit(
                [this](OperationContext* opCtx, boost::optional<Timestamp> ts) {
                    StorageEngine::DropTime dropTime = ts && !ts->isNull()
                        ? StorageEngine::DropTime{StorageEngine::StableTimestamp{*ts}}
                        : StorageEngine::DropTime{StorageEngine::Immediate{}};

                    if (_resumeStateTempRecordStore) {
                        _resumeStateTempRecordStore->drop(opCtx, dropTime);
                    }
                    for (auto& index : _indexes) {
                        index.block->dropTemporaryTables(opCtx, dropTime);
                    }
                });

            wunit.commit();
            _buildIsCleanedUp = true;
            return;
        } catch (const StorageUnavailableException&) {
            continue;
        } catch (const DBException& e) {
            if (e.toStatus() == ErrorCodes::ExceededMemoryLimit)
                continue;
            LOGV2_ERROR(20393,
                        "Caught exception while cleaning up partially built indexes",
                        "error"_attr = redact(e));
        } catch (const std::exception& e) {
            LOGV2_ERROR(20394,
                        "Caught exception while cleaning up partially built indexes",
                        "error"_attr = e.what());
        } catch (...) {
            LOGV2_ERROR(20395,
                        "Caught unknown exception while cleaning up partially built indexes");
        }
        fassertFailed(18644);
    }
}

void MultiIndexBlock::ignoreUniqueConstraint() {
    _ignoreUnique = true;
}

MultiIndexBlock::OnInitFn MultiIndexBlock::makeTimestampedIndexOnInitFn(OperationContext* opCtx,
                                                                        const CollectionPtr& coll) {
    return [opCtx, ns = coll->ns()] {
        opCtx->getServiceContext()->getOpObserver()->onStartIndexBuildSinglePhase(opCtx, ns);
    };
}

StatusWith<std::vector<BSONObj>> MultiIndexBlock::init(
    OperationContext* opCtx,
    CollectionWriter& collection,
    const std::vector<IndexBuildInfo>& indexes,
    OnInitFn onInit,
    const InitMode initMode,
    const boost::optional<ResumeIndexInfo>& resumeInfo,
    const boost::optional<size_t> maxMemoryUsageBytes) {
    invariant(
        shard_role_details::getLocker(opCtx)->isCollectionLockedForMode(collection->ns(), MODE_X),
        str::stream() << "Collection " << collection->ns().toStringForErrorMsg() << " with UUID "
                      << collection->uuid() << " is holding the incorrect lock");
    _collectionUUID = collection->uuid();

    _buildIsCleanedUp = false;
    _initialDrainTailsCaptured = false;

    invariant(_indexes.empty());
    // Reserve the indexes upfront so that any references to them remain valid.
    _indexes.reserve(indexes.size());

    _wasResumed = resumeInfo.has_value();
    _resumeCountPending = _wasResumed && resumeInfo->getResumesWithoutProgress().has_value();
    if (resumeInfo) {
        _setPhase(resumeInfo->getPhase());
    }

    bool forRecovery = initMode == InitMode::Recovery;
    // Guarantees that exceptions cannot be returned from index builder initialization except for
    // WriteConflictExceptions, which should be dealt with by the caller.
    try {
        WriteUnitOfWork wunit(opCtx);

        // On rollback in init(), cleans up _indexes so that ~MultiIndexBlock doesn't try to clean
        // up _indexes manually (since the changes were already rolled back). Due to this, it is
        // thus legal to call init() again after it fails.
        shard_role_details::getRecoveryUnit(opCtx)->onRollback([this](OperationContext*) {
            _indexes.clear();
            _buildIsCleanedUp = true;
        });

        for (const auto& indexBuildInfo : indexes) {
            const auto& info = indexBuildInfo.spec;
            if (info["background"].isBoolean() && !info["background"].Bool()) {
                LOGV2(20383,
                      "Ignoring obsolete { background: false } index build option because all "
                      "indexes are built in the background with the hybrid method");
            }
        }

        std::vector<BSONObj> indexInfoObjs;
        indexInfoObjs.reserve(indexes.size());
        std::size_t eachIndexBuildMaxMemoryUsageBytes =
            getEachIndexBuildMaxMemoryUsageBytes(maxMemoryUsageBytes, indexes.size());
        auto eachIndexBuildMaxMemoryUsageBytesSource =
            makeEachIndexBuildMaxMemoryUsageBytesSource(maxMemoryUsageBytes, indexes.size());

        // First do a pass over all indexes we have been requested to build to see if there are any
        // conflicts with existing indexes. We do this without adding anything to the index catalog
        // so we can distinguish between conflicts against already existing indexes and the specs
        // we've been requested to build. We skip this step when initializing unfinished index
        // builds during startup recovery as they are already in the index catalog.
        if (!forRecovery) {
            for (const auto& indexBuildInfo : indexes) {
                const auto& info = indexBuildInfo.spec;
                auto status = collection->getIndexCatalog()
                                  ->prepareSpecForCreate(opCtx, collection.get(), info, resumeInfo)
                                  .getStatus();
                if (!status.isOK()) {
                    return status;
                }
            }
        }

        // Initializing individual index build blocks below performs un-timestamped writes to the
        // durable catalog. It's possible for the onInit function to set multiple timestamps
        // depending on the index build codepath taken. Once to persist the index build entry in the
        // 'config.system.indexBuilds' collection and another time to log the operation using
        // onStartIndexBuild(). It's imperative that the durable catalog writes are timestamped at
        // the same time as onStartIndexBuild() is to avoid rollback issues.
        if (onInit) {
            onInit();
        }

        // When we're replicating container writes, we need to create the table immediately since
        // that means its creation is being replicated by the start of the index build. On resume,
        // the table was already created (and persisted) by the original start, so reopen it
        // instead. Otherwise, we can wait to create it until its first use in case it's not
        // needed. This must happen after onInit(), which is what timestamps this operation.
        if (_containerWriteBehavior == ContainerWriteBehavior::kReplicate && _isResumable) {
            _resumeStateTempRecordStore.emplace(opCtx,
                                                ident::generateNewIndexBuildIdent(*_buildUUID),
                                                resumeInfo
                                                    ? LazyRecordStore::CreateMode::openExisting
                                                    : LazyRecordStore::CreateMode::immediate);
        } else if (_containerWriteBehavior == ContainerWriteBehavior::kDoNotReplicate) {
            _resumeStateTempRecordStore.emplace(
                opCtx,
                ident::generateNewInternalIdent(kResumableIndexIdentStem),
                LazyRecordStore::CreateMode::deferred);
        }

        // Then proceed to start the index builds. If we encounter conflicts for the index specs at
        // this point we know it is a conflict between the indexes we are requested to build.
        for (size_t i = 0; i < indexes.size(); i++) {
            BSONObj info = indexes[i].spec;
            if (!forRecovery) {
                // We skip this step when initializing unfinished index builds during startup
                // recovery as they are already in the index catalog.
                StatusWith<BSONObj> statusWithInfo =
                    collection->getIndexCatalog()->prepareSpecForCreate(
                        opCtx, collection.get(), info, resumeInfo);
                Status status = statusWithInfo.getStatus();
                if (!status.isOK()) {
                    // If we were given two identical indexes to build, we will return an error to
                    // the user. We need to convert this error into something that is not retryable.
                    // The create index command automatically retrys for the
                    // IndexBuildAlreadyInProgress error as it interprets it as an existing index
                    // build.
                    if (status == ErrorCodes::IndexBuildAlreadyInProgress) {
                        return {ErrorCodes::OperationFailed,
                                "Cannot build two identical indexes. Try again without duplicate "
                                "indexes."};
                    }
                    return status;
                }
                info = statusWithInfo.getValue();
            }
            indexInfoObjs.push_back(info);

            boost::optional<TimeseriesOptions> options = collection->getTimeseriesOptions();
            if (options &&
                timeseries::doesBucketsIndexIncludeMeasurement(
                    opCtx, collection->ns(), *options, info)) {
                invariant(collection->getTimeseriesMixedSchemaBucketsState().isValid());
                _containsIndexBuildOnTimeseriesMeasurement = true;
            }

            boost::optional<IndexStateInfo> stateInfo;
            auto& index = _indexes.emplace_back();
            index.block =
                std::make_unique<IndexBuildBlock>(collection->ns(), info, _method, _buildUUID);
            if (resumeInfo) {
                auto resumeInfoIndexes = resumeInfo->getIndexes();
                // Find the resume information that corresponds to this spec.
                auto stateInfoIt = std::find_if(resumeInfoIndexes.begin(),
                                                resumeInfoIndexes.end(),
                                                [&info](const IndexStateInfo& indexInfo) {
                                                    return info.woCompare(indexInfo.getSpec()) == 0;
                                                });
                uassert(ErrorCodes::NoSuchKey,
                        str::stream() << "Unable to locate resume information for " << info
                                      << " due to inconsistent resume information for index build "
                                      << _buildUUID << " on namespace "
                                      << collection->ns().toStringForErrorMsg() << "("
                                      << _collectionUUID << ")",
                        stateInfoIt != resumeInfoIndexes.end());

                auto indexTableResumeBehavior = [&] {
                    switch (_containerWriteBehavior) {
                        case ContainerWriteBehavior::kDoNotReplicate:
                            // When not replicating container writes, it is required that the load
                            // phase uses a new table. Thus, if we're in that phase, recreate it.
                            return resumeInfo->getPhase() == IndexBuildPhaseEnum::kBulkLoad
                                ? IndexBuildBlock::IndexTableResumeBehavior::recreate
                                : IndexBuildBlock::IndexTableResumeBehavior::keep;
                        case ContainerWriteBehavior::kReplicate:
                            // When replicating container writes, it is never required to use a new
                            // table. Further, recreating the table is inherently not a replicated
                            // operation.
                            return IndexBuildBlock::IndexTableResumeBehavior::keep;
                    }
                    MONGO_UNREACHABLE;
                }();

                stateInfo = *stateInfoIt;
                index.lastSpilledRecordId = stateInfo->getLastSpilledRecordId();
                if (stateInfo->getRanges() && !stateInfo->getRanges()->empty()) {
                    _anyIndexSpilled = true;
                }
                auto status = index.block->initForResume(opCtx,
                                                         collection.getWritableCollection(opCtx),
                                                         indexes[i],
                                                         indexTableResumeBehavior);
                if (!status.isOK())
                    return status;
            } else {
                auto status = index.block->init(
                    opCtx, collection.getWritableCollection(opCtx), indexes[i], forRecovery);
                if (!status.isOK())
                    return status;
            }

            auto indexCatalogEntry =
                index.block->getWritableEntry(opCtx, collection.getWritableCollection(opCtx));
            index.real = indexCatalogEntry->accessMethod();

            if (auto status = index.real->initializeAsEmpty(); !status.isOK())
                return status;

            struct ContainerSpillYielder final : public sorter::SpillCallbacks {
                ContainerSpillYielder(OperationContext* opCtx,
                                      MultiIndexBlock& block,
                                      boost::optional<RecordId>& lastSpilledRecordId,
                                      size_t i)
                    : opCtx(opCtx), block(block), lastSpilledRecordId(lastSpilledRecordId), i(i) {}

                void preSpill() override {
                    if (!block._exec) {
                        return;
                    }
                    block._objToIndex = block._objToIndex.getOwned();
                    block._exec->saveState();
                }

                void onSpill() override {
                    hangAfterIndexBuildSpillBeforeStatePersisted.pauseWhileSet();
                    block._anyIndexSpilled = true;
                    lastSpilledRecordId = block._lastRecordIdInserted;
                    if (block._isResumable) {
                        block._writeIndexStateInfoToContainer(opCtx, i);
                    }
                }

                void postSpill() override {
                    if (!block._exec || interrupted) {
                        return;
                    }
                    block._exec->restoreState(nullptr);
                }

                void onSpillBatch() override {
                    interrupted = true;
                    auto resources = yieldTransactionResourcesFromOperationContext(opCtx);

                    CurOp::get(opCtx)->yielded();

                    try {
                        hangDuringIndexBuildSpillYield.pauseWhileSet(opCtx);

                        // Pay off the bytes written since the last batch boundary here, while the
                        // transaction resources are yielded, so the throttle sleeps without
                        // holding locks or pinning a storage snapshot. Any bytes left over when
                        // the spill ends are carried into the next spill's first boundary.
                        if (bytesSinceYield > 0 && block._scanContainerWriteThrottle) {
                            block._scanContainerWriteThrottle->awaitIfNeeded(opCtx,
                                                                             bytesSinceYield);
                            bytesSinceYield = 0;
                        }
                    } catch (...) {
                        resources.transitionTransactionResourcesToFailedState(opCtx);
                        throw;
                    }

                    restoreTransactionResourcesToOperationContext(opCtx, std::move(resources));
                    interrupted = false;
                }

                // Accumulates only; the throttle wait itself runs in 'onSpillBatch' so that it
                // sleeps during the yield. The throttle is only engaged while the collection scan
                // phase is running, so spills from any other phase are not paced.
                void onChunkWritten(int64_t bytesWritten) override {
                    if (block._scanContainerWriteThrottle) {
                        bytesSinceYield += bytesWritten;
                    }
                }

                OperationContext* opCtx;
                MultiIndexBlock& block;
                boost::optional<RecordId>& lastSpilledRecordId;
                size_t i;
                bool interrupted = false;
                int64_t bytesSinceYield = 0;
            };

            std::unique_ptr<sorter::SpillCallbacks> spillCallbacks;
            if (_containerWriteBehavior == ContainerWriteBehavior::kReplicate) {
                spillCallbacks = std::make_unique<ContainerSpillYielder>(
                    opCtx, *this, index.lastSpilledRecordId, i);
            }
            index.bulk = index.real->initiateBulk(opCtx,
                                                  collection.get(),
                                                  indexCatalogEntry,
                                                  makeSpiller(opCtx,
                                                              indexCatalogEntry,
                                                              stateInfo,
                                                              index.real->getSorterFileStats(),
                                                              index.real->getSorterContainerStats(),
                                                              collection->ns().dbName(),
                                                              _containerWriteBehavior,
                                                              std::move(spillCallbacks)),
                                                  eachIndexBuildMaxMemoryUsageBytesSource,
                                                  stateInfo,
                                                  collection->ns().dbName(),
                                                  _containerWriteBehavior);

            const IndexDescriptor* descriptor = indexCatalogEntry->descriptor();

            // ConstraintEnforcement is checked dynamically via callback (shouldRelaxConstraints) on
            // steady state replication. On other modes, constraints are always relaxed.
            index.options.getKeysMode = initMode == InitMode::SteadyState
                ? InsertDeleteOptions::ConstraintEnforcementMode::kRelaxConstraintsCallback
                : InsertDeleteOptions::ConstraintEnforcementMode::kRelaxConstraints;
            // Foreground index builds have to check for duplicates. Other index builds can relax
            // constraints and check for violations at commit-time.
            index.options.dupsAllowed = _method == IndexBuildMethodEnum::kForeground
                ? !descriptor->unique() || _ignoreUnique
                : true;

            LOGV2(20384,
                  "Index build: starting",
                  "buildUUID"_attr = _buildUUID,
                  "collectionUUID"_attr = _collectionUUID,
                  logAttrs(collection->ns()),
                  "properties"_attr = *descriptor,
                  "specIndex"_attr = i,
                  "numSpecs"_attr = indexes.size(),
                  "method"_attr = idl::serialize(_method),
                  "ident"_attr = indexCatalogEntry->getIdent(),
                  "indexBuildInfo"_attr = indexes[i].toBSON(),
                  "collectionIdent"_attr = collection->getSharedIdent()->getIdent(),
                  "maxTemporaryMemoryUsageMB"_attr =
                      eachIndexBuildMaxMemoryUsageBytes / 1024 / 1024);

            index.filterExpression = indexCatalogEntry->getFilterExpression();
        }

        shard_role_details::getRecoveryUnit(opCtx)->onCommit(
            [ns = collection->ns(), this](OperationContext*, boost::optional<Timestamp> commitTs) {
                if (!_buildUUID) {
                    return;
                }
                LOGV2(20346,
                      "Index build: initialized",
                      "buildUUID"_attr = _buildUUID,
                      "collectionUUID"_attr = _collectionUUID,
                      logAttrs(ns),
                      "initializationTimestamp"_attr = commitTs);
            });

        wunit.commit();
        return indexInfoObjs;
    } catch (const StorageUnavailableException&) {
        throw;
    } catch (...) {
        return exceptionToStatus().withContext(
            str::stream() << "Caught exception during index builder (" << _buildUUID
                          << ") initialization on namespace "
                          << collection->ns().toStringForErrorMsg() << " (" << _collectionUUID
                          << "). " << indexes.size() << " index specs provided. First index spec: "
                          << (indexes.empty() ? BSONObj() : indexes[0].spec));
    }
}

Status MultiIndexBlock::insertAllDocumentsInCollection(
    OperationContext* opCtx,
    const NamespaceStringOrUUID& nssOrUUID,
    const boost::optional<RecordId>& resumeAfterRecordId) {
    invariant(!shard_role_details::getLocker(opCtx)->inAWriteUnitOfWork());
    // Primary-driven index builds need to replicate container writes.
    auto operationType = _containerWriteBehavior == ContainerWriteBehavior::kReplicate
        ? AcquisitionPrerequisites::kWrite
        : AcquisitionPrerequisites::kUnreplicatedWrite;
    // TODO SERVER-109542: Use regular ShardRole acquisitions for read.
    boost::optional<CollectionAcquisition> collection =
        shard_role_nocheck::acquireLocalCollectionNoConsistentCatalog(
            opCtx, nssOrUUID, operationType, MODE_IX);
    tassert(7683100, "Expected collection to exist", collection->exists());

    // This is stable under the collection lock. If the index build had been aborted, this opCtx
    // would have been interrupted.
    invariant(!_buildIsCleanedUp);

    // Ensure any resources acquired by replicated sorters get released.
    ON_BLOCK_EXIT([this] { _releaseReplicatedSorters(); });

    // UUIDs are not guaranteed during startup because the check happens after indexes are rebuilt.
    if (_collectionUUID) {
        invariant(_collectionUUID.value() == collection->uuid());
    }

    // Refrain from persisting any multikey updates as a result from building the index. Instead,
    // accumulate them in the `MultikeyPathTracker` and do the write as part of the update that
    // commits the index.
    auto& multikeyPathTracker = MultikeyPathTracker::get(opCtx);
    ScopeGuard stopTracker(
        [&multikeyPathTracker] { multikeyPathTracker.stopTrackingMultikeyPathInfo(); });
    if (multikeyPathTracker.isTrackingMultikeyPathInfo()) {
        stopTracker.dismiss();
    } else {
        multikeyPathTracker.startTrackingMultikeyPathInfo();
    }

    const char* curopMessage = "Index Build: scanning collection";
    ProgressMeterHolder progress;
    {
        // We use the number of records to track progress, so it should be fine to read from latest
        // and get a potentially slightly incorrect value here. Without this block, we trip an
        // assertion because we are performing a nested acquisition where the outer acquisition is a
        // write acquisition and uses kNoTimestamp whereas the inner acquisition is a read and would
        // require kLastApplied.
        AllowReadFromLatestOnSecondaryBlock_UNSAFE allowReadFromLatest(opCtx);
        std::unique_lock<Client> lk(*opCtx->getClient());
        progress.set(lk,
                     CurOp::get(opCtx)->setProgress(
                         lk, curopMessage, collection->getCollectionPtr()->numRecords(opCtx)),
                     opCtx);
    }

    hangAfterSettingUpIndexBuild.executeIf(
        [buildUUID = _buildUUID, opCtx = opCtx](const BSONObj& data) {
            // Hang the build after the curOP info is set up.
            LOGV2(20387,
                  "Hanging index build due to failpoint 'hangAfterSettingUpIndexBuild'",
                  "buildUUID"_attr = buildUUID);
            auto yieldedTransactionResources = yieldTransactionResourcesFromOperationContext(opCtx);
            hangAfterSettingUpIndexBuild.pauseWhileSet();
            restoreTransactionResourcesToOperationContext(opCtx,
                                                          std::move(yieldedTransactionResources));
        },
        [buildUUID = _buildUUID](const BSONObj& data) {
            if (!buildUUID || !data.hasField("buildUUIDs")) {
                return true;
            }

            auto buildUUIDs = data.getObjectField("buildUUIDs");
            return std::any_of(
                buildUUIDs.begin(), buildUUIDs.end(), [buildUUID = *buildUUID](const auto& elem) {
                    return UUID::parse(elem.String()) == buildUUID;
                });
        });

    if (MONGO_unlikely(hangAfterSettingUpIndexBuildUnlocked.shouldFail())) {
        uassert(4585200, "failpoint may not be set on foreground indexes", isBackgroundBuilding());

        // Unlock before hanging so replication recognizes we've completed.
        auto yieldedTransactionResources = yieldTransactionResourcesFromOperationContext(opCtx);

        LOGV2(4585201,
              "Hanging index build with no locks due to 'hangAfterSettingUpIndexBuildUnlocked' "
              "failpoint");
        hangAfterSettingUpIndexBuildUnlocked.pauseWhileSet();

        restoreTransactionResourcesToOperationContext(opCtx,
                                                      std::move(yieldedTransactionResources));
    }

    // If the collection is empty we can skip the collection scan and committing the bulk loader.
    // Note that this cannot use numRecords, as that's a fastcount and may be wrong.
    if (collection->getCollectionPtr()->isEmpty(opCtx)) {
        _setPhase(IndexBuildPhaseEnum::kBulkLoad);
        return Status::OK();
    }

    size_t numScanRestarts = 0;
    bool restartCollectionScan = false;
    Timer timer;

    auto restart = [&](const DBException& ex) {
        // Discard the previous CollectionAcquisition.
        collection.reset();

        // Forced replica set re-configs will clear the majority committed snapshot, which may be
        // used by the collection scan. The collection scan will restart from the beginning in this
        // case. Capped cursors are invalidated when the document they were positioned on gets
        // deleted. Two-phase builds restart the collection scan in both cases.
        restartCollectionScan = true;
        logAndBackoff(5470300,
                      ::mongo::logv2::LogComponent::kIndex,
                      logv2::LogSeverity::Info(),
                      ++numScanRestarts,
                      "Index build: collection scan restarting",
                      "buildUUID"_attr = _buildUUID,
                      "collectionUUID"_attr = _collectionUUID,
                      "totalRecords"_attr = progress.get(WithLock::withoutLock())->hits(),
                      "duration"_attr = duration_cast<Milliseconds>(timer.elapsed()),
                      "phase"_attr = idl::serialize(_phase),
                      "collectionScanPosition"_attr = _lastRecordIdInserted,
                      "readSource"_attr = RecoveryUnit::toString(
                          shard_role_details::getRecoveryUnit(opCtx)->getTimestampReadSource()),
                      "error"_attr = ex);

        // Primary-driven builds never read at majority and tolerate deleted scan positions, so
        // neither restart trigger applies to them.
        tassert(11951200,
                "Primary-driven index build cannot restart collection scan",
                _method != IndexBuildMethodEnum::kPrimaryDriven);

        collection = shard_role_nocheck::acquireLocalCollectionNoConsistentCatalog(
            opCtx, nssOrUUID, AcquisitionPrerequisites::kUnreplicatedWrite, MODE_IX);
        tassert(7683101, "Expected collection to exist", collection->exists());

        // UUIDs are not guaranteed during startup because the check happens after indexes are
        // rebuilt.
        if (_collectionUUID) {
            tassert(7683102,
                    "Collection uuid does not match the expected",
                    _collectionUUID.value() == collection->uuid());
        }

        _lastRecordIdInserted = boost::none;
        for (auto& index : _indexes) {
            auto indexCatalogEntry = index.block->getEntry(opCtx, collection->getCollectionPtr());
            // Only two-phase builds restart, so there are no SpillCallbacks to install.
            index.bulk = index.real->initiateBulk(
                opCtx,
                collection->getCollectionPtr(),
                indexCatalogEntry,
                makeSpiller(opCtx,
                            indexCatalogEntry,
                            /*stateInfo=*/boost::none,
                            index.real->getSorterFileStats(),
                            index.real->getSorterContainerStats(),
                            collection->nss().dbName(),
                            _containerWriteBehavior,
                            nullptr),
                makeEachIndexBuildMaxMemoryUsageBytesSource(boost::none, _indexes.size()),
                /*stateInfo=*/boost::none,
                collection->nss().dbName(),
                _containerWriteBehavior);
        }
    };

    do {
        tassert(7683103, "Expected CollectionAcquisition to be initialized", collection);
        restartCollectionScan = false;
        {
            // We use the number of records to track progress, so it should be fine to read from
            // latest and get a potentially slightly incorrect value here. Without this block, we
            // trip an assertion because we are performing a nested acquisition where the outer
            // acquisition is a write acquisition and uses kNoTimestamp whereas the inner
            // acquisition is a read and would require kLastApplied.
            AllowReadFromLatestOnSecondaryBlock_UNSAFE allowReadFromLatest(opCtx);
            std::unique_lock<Client> lk(*opCtx->getClient());
            progress.get(lk)->reset(collection->getCollectionPtr()->numRecords(opCtx));
        }
        timer.reset();

        try {
            // Resumable two-phase builds can only be resumed prior to the oplog recovery phase of
            // startup. When restarting the collection scan, any saved index build progress is lost.
            _doCollectionScan(opCtx,
                              *collection,
                              numScanRestarts == 0 ? resumeAfterRecordId : boost::none,
                              &progress);

            LOGV2(20391,
                  "Index build: collection scan done",
                  "buildUUID"_attr = _buildUUID,
                  "collectionUUID"_attr = _collectionUUID,
                  logAttrs(collection->nss()),
                  "totalRecords"_attr = progress.get(WithLock::withoutLock())->hits(),
                  "readSource"_attr = RecoveryUnit::toString(
                      shard_role_details::getRecoveryUnit(opCtx)->getTimestampReadSource()),
                  "duration"_attr = duration_cast<Milliseconds>(timer.elapsed()));
        } catch (const ExceptionFor<ErrorCodes::ReadConcernMajorityNotAvailableYet>& ex) {
            restart(ex);
        } catch (const ExceptionFor<ErrorCodes::CappedPositionLost>& ex) {
            restart(ex);
        } catch (DBException& ex) {
            auto readSource = shard_role_details::getRecoveryUnit(opCtx)->getTimestampReadSource();
            LOGV2(4984704,
                  "Index build: collection scan stopped",
                  "buildUUID"_attr = _buildUUID,
                  "collectionUUID"_attr = _collectionUUID,
                  "totalRecords"_attr = progress.get(WithLock::withoutLock())->hits(),
                  "duration"_attr = duration_cast<Milliseconds>(timer.elapsed()),
                  "phase"_attr = idl::serialize(_phase),
                  "collectionScanPosition"_attr = _lastRecordIdInserted,
                  "readSource"_attr = RecoveryUnit::toString(readSource),
                  "error"_attr = ex);
            ex.addContext(str::stream()
                          << "collection scan stopped. totalRecords: "
                          << progress.get(WithLock::withoutLock())->hits()
                          << "; durationMillis: " << duration_cast<Milliseconds>(timer.elapsed())
                          << "; phase: " << idl::serialize(_phase)
                          << "; collectionScanPosition: " << _lastRecordIdInserted
                          << "; readSource: " << RecoveryUnit::toString(readSource));
            return ex.toStatus();
        }
    } while (restartCollectionScan);

    if (MONGO_unlikely(hangAfterStartingIndexBuildUnlocked.shouldFail())) {
        // Unlock before hanging so replication recognizes we've completed.
        auto yieldedTransactionResources = yieldTransactionResourcesFromOperationContext(opCtx);

        LOGV2(20390,
              "Hanging index build with no locks due to 'hangAfterStartingIndexBuildUnlocked' "
              "failpoint");
        hangAfterStartingIndexBuildUnlocked.pauseWhileSet();

        if (isBackgroundBuilding()) {
            restoreTransactionResourcesToOperationContext(opCtx,
                                                          std::move(yieldedTransactionResources));
        } else {
            invariant(false,
                      "the hangAfterStartingIndexBuildUnlocked failpoint can't be turned off for "
                      "foreground index builds");
        }
    }

    {
        std::unique_lock<Client> lk(*opCtx->getClient());
        progress.get(lk)->finished();
    }

    tassert(7683104, "Expected CollectionAcquisition to be initialized", collection);
    Status ret = dumpInsertsFromBulk(opCtx, *collection);
    if (!ret.isOK())
        return ret;

    return Status::OK();
}

void MultiIndexBlock::_doCollectionScan(OperationContext* opCtx,
                                        const CollectionAcquisition& collection,
                                        const boost::optional<RecordId>& resumeAfterRecordId,
                                        ProgressMeterHolder* progress) {
    PlanYieldPolicy::YieldPolicy yieldPolicy;
    if (isBackgroundBuilding()) {
        yieldPolicy = PlanYieldPolicy::YieldPolicy::YIELD_AUTO;
    } else {
        yieldPolicy = PlanYieldPolicy::YieldPolicy::WRITE_CONFLICT_RETRY_ONLY;
    }

    // A primary-driven build does not restart its scan, since its spills may already be replicated.
    // It also resumes on a live replica set, so its resume record may have been deleted. Skipping
    // deleted records is safe since the side writes table records their deletes.
    _exec = getCollectionScanExecutor(opCtx,
                                      collection,
                                      yieldPolicy,
                                      CollectionScanDirection::kForward,
                                      resumeAfterRecordId,
                                      /*tolerateDeletedScanPosition=*/_method ==
                                          IndexBuildMethodEnum::kPrimaryDriven);
    ON_BLOCK_EXIT([this] {
        _exec.reset();
        _objToIndex = BSONObj{};
    });

    // The phase will be kCollectionScan when resuming an index build from the collection
    // scan phase.
    invariant(_phase == IndexBuildPhaseEnum::kInitialized ||
                  _phase == IndexBuildPhaseEnum::kCollectionScan,
              idl::serialize(_phase));

    // If transitioning from initialization to the scan phase, seed the index build container.
    if (_setPhase(IndexBuildPhaseEnum::kCollectionScan) == IndexBuildPhaseEnum::kInitialized) {
        _writeAllStateToContainer(opCtx);
    }

    // If a key constraint violation is found, it may be suppressed and written to the constraint
    // violations side table. The plan executor must be passed down to save and restore the
    // cursor around the side table write in case any write conflict exception occurs that would
    // otherwise reposition the cursor unexpectedly. The spiller's writeConflictRetry path is
    // handled separately by the SpillCallbacks installed at spiller construction in init().
    std::function<void()> saveCursorBeforeWrite = [this] {
        // Own _objToIndex so it stays valid when the cursor is closed; a WCE may occur during a
        // write to one index and _objToIndex must still be usable for the retry or for writes to
        // other indexes.
        _objToIndex = _objToIndex.getOwned();
        _exec->saveState();
    };
    std::function<void()> restoreCursorAfterWrite = [this] {
        _exec->restoreState(nullptr);
    };
    const auto onSuppressedError = makeOnSuppressedErrorFn(
        collection.getCollectionPtr(), saveCursorBeforeWrite, restoreCursorAfterWrite);

    // Only spills that are replicated container writes are worth pacing; the file-based spiller
    // writes to local scratch space and does not compete with the foreground workload. Engaging
    // the throttle here rather than in init() is what scopes it to the scan phase. The spill
    // callbacks wait on it from their batch-boundary yield, with locks released and the collection
    // scan executor saved, so the throttle's sleep does not hold locks or pin a storage snapshot.
    if (_containerWriteBehavior == ContainerWriteBehavior::kReplicate) {
        _scanContainerWriteThrottle = makeScanContainerWriteThrottle(opCtx);
    }
    ON_BLOCK_EXIT([&] { _scanContainerWriteThrottle = boost::none; });

    int64_t docsScanned{0};
    int64_t docsScannedSinceUpdate{0};
    int64_t bytesScanned{0};
    int64_t bytesScannedSinceUpdate{0};
    int64_t docsIndexedFromScan{0};
    ON_BLOCK_EXIT([&] {
        docsScannedCounter.add(docsScannedSinceUpdate);
        bytesScannedCounter.add(bytesScannedSinceUpdate);
    });

    RecordId loc;
    PlanExecutor::ExecState state;
    while (PlanExecutor::ADVANCED == (state = _exec->getNext(&_objToIndex, &loc)) ||
           MONGO_unlikely(hangAfterStartingIndexBuild.shouldFail())) {
        opCtx->checkForInterrupt();

        if (PlanExecutor::ADVANCED != state) {
            continue;
        }

        auto byteSize = _objToIndex.objsize();
        docsScanned++;
        docsScannedSinceUpdate++;
        bytesScanned += byteSize;
        bytesScannedSinceUpdate += byteSize;
        if (docsScannedSinceUpdate >= kMetricUpdateIntervalDocCount) {
            docsScannedCounter.add(docsScannedSinceUpdate);
            bytesScannedCounter.add(bytesScannedSinceUpdate);
            docsScannedSinceUpdate = 0;
            bytesScannedSinceUpdate = 0;
            {
                // We use the number of records to track progress, so it should be fine to read from
                // latest and get a potentially slightly incorrect value here. Without this block,
                // we trip an assertion because we are performing a nested acquisition where the
                // outer acquisition is a write acquisition and uses kNoTimestamp whereas the inner
                // acquisition is a read and would require kLastApplied.
                AllowReadFromLatestOnSecondaryBlock_UNSAFE allowReadFromLatest(opCtx);
                std::unique_lock<Client> lk(*opCtx->getClient());
                progress->get(lk)->setTotalWhileRunning(
                    collection.getCollectionPtr()->numRecords(opCtx));
            }
        }

        uassertStatusOK(
            _failPointHangDuringBuild(opCtx,
                                      &hangIndexBuildDuringCollectionScanPhaseBeforeInsertion,
                                      "before",
                                      _objToIndex,
                                      progress->get(WithLock::withoutLock())->hits()));

        // In case there are constraint violations being suppressed, resulting in a write to the
        // side table, WUOW and write conflict exception handling for the side table write are
        // handled internally.

        // If kRelaxConstraints, shouldRelaxConstraints will simply be ignored and all errors
        // suppressed. If kRelaxContraintsCallback, shouldRelaxConstraints is used to determine
        // whether the error is suppressed or an exception is thrown.
        docsIndexedFromScan += uassertStatusOK(_insert(opCtx,
                                                       collection.getCollectionPtr(),
                                                       _objToIndex,
                                                       loc,
                                                       onSuppressedError,
                                                       shouldRelaxConstraints));

        _failPointHangDuringBuild(opCtx,
                                  &hangIndexBuildDuringCollectionScanPhaseAfterInsertion,
                                  "after",
                                  _objToIndex,
                                  progress->get(WithLock::withoutLock())->hits())
            .ignore();

        {
            std::unique_lock<Client> lk(*opCtx->getClient());
            // Go to the next document.
            progress->get(lk)->hit();
        }
    }

    LOGV2(13224800,
          "Index build: inserted keys from filtered documents into per-index sorters",
          logAttrs(collection.getCollectionPtr()->ns()),
          logAttrs(collection.getCollectionPtr()->uuid()),
          "buildUUID"_attr = _buildUUID,
          "numDocsScanned"_attr = docsScanned,
          "numBytesScanned"_attr = bytesScanned,
          "numDocsIndexed"_attr = docsIndexedFromScan,
          "numIndexesToBuild"_attr = _indexes.size());
}

Status MultiIndexBlock::insertSingleDocumentForInitialSyncOrRecovery(
    OperationContext* opCtx,
    const CollectionPtr& collection,
    const BSONObj& doc,
    const RecordId& loc,
    const std::function<void()>& saveCursorBeforeWrite,
    const std::function<void()>& restoreCursorAfterWrite) {
    const auto onSuppressedError =
        makeOnSuppressedErrorFn(collection, saveCursorBeforeWrite, restoreCursorAfterWrite);
    return _insert(opCtx, collection, doc, loc, onSuppressedError).getStatus();
}

StatusWith<int64_t> MultiIndexBlock::_insert(
    OperationContext* opCtx,
    const CollectionPtr& collection,
    const BSONObj& doc,
    const RecordId& loc,
    const IndexAccessMethod::OnSuppressedErrorFn& onSuppressedError,
    const IndexAccessMethod::ShouldRelaxConstraintsFn& shouldRelaxConstraints) {
    invariant(!_buildIsCleanedUp);

    // The detection of mixed-schema data needs to be done before applying the partial filter
    // expression below. Only check for mixed-schema data if it's possible for the time-series
    // collection to have it.
    if (_containsIndexBuildOnTimeseriesMeasurement &&
        collection->getTimeseriesMixedSchemaBucketsState()
            .mustConsiderMixedSchemaBucketsInReads()) {
        auto docHasMixedSchemaData =
            collection->doesTimeseriesBucketsDocContainMixedSchemaData(doc);

        if (docHasMixedSchemaData.isOK() && docHasMixedSchemaData.getValue()) {
            LOGV2(6057700,
                  "Detected mixed-schema data in time-series bucket collection",
                  logAttrs(collection->ns()),
                  logAttrs(collection->uuid()),
                  "recordId"_attr = loc,
                  "control"_attr = redact(doc.getObjectField(timeseries::kBucketControlFieldName)));

            _timeseriesBucketContainsMixedSchemaData = true;
        }
    }

    // Cache the collection and index catalog entry pointers during the collection scan phase. This
    // is necessary for index build performance to avoid looking up the index catalog entry for each
    // insertion into the index table.
    if (_collForScan != collection.get()) {
        _collForScan = collection.get();

        // Reset cached index catalog entry pointers.
        for (size_t i = 0; i < _indexes.size(); i++) {
            _indexes[i].entryForScan = _indexes[i].block->getEntry(opCtx, collection);
        }
    }

    // Update the last record inserted before actually performing the insert. That way if an
    // on-spill callback runs, it can see the most up-to-date position.
    _lastRecordIdInserted = loc;

    int64_t idxBuilderInserts{0};
    for (size_t i = 0; i < _indexes.size(); i++) {
        if (_indexes[i].lastSpilledRecordId && loc <= *_indexes[i].lastSpilledRecordId) {
            // This record was already inserted for this index.
            continue;
        }
        if (_indexes[i].filterExpression &&
            !exec::matcher::matchesBSON(_indexes[i].filterExpression, doc)) {
            continue;
        }

        Status idxStatus = Status::OK();

        // When calling insert, BulkBuilderImpl's Sorter performs file I/O that may result in an
        // exception.
        try {
            idxStatus = _indexes[i].bulk->insert(opCtx,
                                                 collection,
                                                 _indexes[i].entryForScan,
                                                 doc,
                                                 loc,
                                                 _indexes[i].options,
                                                 onSuppressedError,
                                                 shouldRelaxConstraints);
            idxBuilderInserts++;
        } catch (...) {
            return exceptionToStatus();
        }

        if (!idxStatus.isOK())
            return idxStatus;
    }

    return idxBuilderInserts;
}

Status MultiIndexBlock::dumpInsertsFromBulk(OperationContext* opCtx,
                                            const CollectionAcquisition& collection) {
    return dumpInsertsFromBulk(opCtx, collection, nullptr);
}

Status MultiIndexBlock::dumpInsertsFromBulk(
    OperationContext* opCtx,
    const CollectionAcquisition& collection,
    const IndexAccessMethod::RecordIdHandlerFn& onDuplicateRecord) try {
    opCtx->checkForInterrupt();
    invariant(!_buildIsCleanedUp);
    invariant(!shard_role_details::getLocker(opCtx)->inAWriteUnitOfWork());

    // Initial sync adds documents to the sorter using
    // insertSingleDocumentForInitialSyncOrRecovery() instead of delegating to
    // insertDocumentsInCollection() to scan and insert the contents of the collection.
    // Therefore, it is possible for the phase of this MultiIndexBlock to be kInitialized
    // rather than kCollection when this function is called. The phase will be kBulkLoad when
    // resuming an index build from the bulk load phase.
    invariant(_phase == IndexBuildPhaseEnum::kInitialized ||
                  _phase == IndexBuildPhaseEnum::kCollectionScan ||
                  _phase == IndexBuildPhaseEnum::kBulkLoad,
              idl::serialize(_phase));

    // Ensure any resources acquired by replicated sorters get released.
    ON_BLOCK_EXIT([this] { _releaseReplicatedSorters(); });

    for (auto&& index : _indexes) {
        // If the build has spilled, force all builders to spill their in-memory remainder so the
        // persisted sorter is a complete copy and it's safe to resume from the load phase.
        index.bulk->done(/*forceSpill=*/_anyIndexSpilled);
    }

    // If the phase changed and the build has spilled, write the new phase to the index build
    // container.
    if (_setPhase(IndexBuildPhaseEnum::kBulkLoad) != IndexBuildPhaseEnum::kBulkLoad &&
        _anyIndexSpilled) {
        _writeIndexBuildMetadataToContainer(opCtx);
    }

    // Doesn't allow yielding when in a foreground index build.
    const int32_t kYieldIterations =
        isBackgroundBuilding() ? internalIndexBuildBulkLoadYieldIterations.load() : 0;

    const bool shouldThrottleContainerWrites =
        _containerWriteBehavior == ContainerWriteBehavior::kReplicate;
    auto containerWriteThrottle = makeBulkLoadContainerWriteThrottle(opCtx);
    int64_t bytesSinceLastYield = 0;

    for (size_t i = 0; i < _indexes.size(); i++) {
        // When onDuplicateRecord is passed, 'dupsAllowed' should be passed to reflect whether or
        // not the index is unique.
        bool dupsAllowed = (onDuplicateRecord)
            ? !_indexes[i]
                   .block->getEntry(opCtx, collection.getCollectionPtr())
                   ->descriptor()
                   ->unique()
            : _indexes[i].options.dupsAllowed;
        const IndexCatalogEntry* entry =
            _indexes[i].block->getEntry(opCtx, collection.getCollectionPtr());
        LOGV2_DEBUG(20392,
                    1,
                    "Index build: inserting from external sorter into index",
                    "index"_attr = entry->descriptor()->indexName(),
                    "buildUUID"_attr = _buildUUID);

        /**
         * Abandon the current snapshot and release then reacquire locks. Tests that target the
         * behavior of bulk index builds that yield can use failpoints to stall this yield.
         */
        const auto yieldFn = [&collection,
                              indexIdent = entry->getIdent(),
                              &containerWriteThrottle,
                              &bytesSinceLastYield](OperationContext* opCtx)
            -> std::pair<const CollectionPtr*, const IndexCatalogEntry*> {
            // Releasing locks means a new snapshot should be acquired when restored.
            auto yieldedTransactionResources = yieldTransactionResourcesFromOperationContext(opCtx);
            shard_role_details::getRecoveryUnit(opCtx)->abandonSnapshot();

            // Track the number of yields in CurOp.
            CurOp::get(opCtx)->yielded();

            // Record the number of bytes that have been written since the last yield, throttle if
            // necessary. The wait sleeps on an interruptible opCtx->sleepFor, so it throws when the
            // build is killed; transition the yield resources to failed state before letting the
            // exception bubble up.
            if (bytesSinceLastYield > 0) {
                try {
                    containerWriteThrottle.awaitIfNeeded(opCtx, bytesSinceLastYield);
                } catch (...) {
                    yieldedTransactionResources.transitionTransactionResourcesToFailedState(opCtx);
                    throw;
                }
                bytesSinceLastYield = 0;
            }

            auto failPointHang = [opCtx, ns = collection.nss()](FailPoint* fp) {
                fp->executeIf(
                    [fp](auto&&) {
                        LOGV2(5180600, "Hanging index build during bulk load yield");
                        fp->pauseWhileSet();
                    },
                    [opCtx, &ns](auto&& config) {
                        return NamespaceStringUtil::parseFailPointData(config, "namespace") == ns;
                    });
            };
            failPointHang(&hangDuringIndexBuildBulkLoadYield);
            failPointHang(&hangDuringIndexBuildBulkLoadYieldSecond);

            restoreTransactionResourcesToOperationContext(opCtx,
                                                          std::move(yieldedTransactionResources));

            // After yielding, the latest instance of the collection is fetched and can be
            // different from the collection instance prior to yielding. For this reason we need
            // to refresh the index entry pointer.
            if (!collection.exists()) {
                return {&collection.getCollectionPtr(), nullptr};
            }

            return {&collection.getCollectionPtr(),
                    collection.getCollectionPtr()->getIndexCatalog()->findIndexByIdent(
                        opCtx, indexIdent, IndexCatalog::InclusionPolicy::kUnfinished)};
        };

        const bool periodicResumeStateWrites = _isResumable &&
            _containerWriteBehavior == ContainerWriteBehavior::kReplicate && _anyIndexSpilled;
        Status status = _indexes[i].bulk->commit(
            opCtx,
            *shard_role_details::getRecoveryUnit(opCtx),
            &collection.getCollectionPtr(),
            entry,
            dupsAllowed,
            kYieldIterations,
            [&](const CollectionPtr& coll, const key_string::View& duplicateKey) {
                // Do not record duplicates when explicitly ignored. This may be the case on
                // secondaries.
                if (!dupsAllowed || onDuplicateRecord || _ignoreUnique ||
                    !entry->indexBuildInterceptor()) {
                    return Status::OK();
                }
                return writeConflictRetry(
                    opCtx, "recordingDuplicateKey", entry->getNSSFromCatalog(opCtx), [&] {
                        WriteUnitOfWork wuow(opCtx);
                        Status status = entry->indexBuildInterceptor()->recordDuplicateKey(
                            opCtx, coll, entry, duplicateKey);
                        if (status.isOK()) {
                            wuow.commit();
                        }
                        return status;
                    });
            },
            onDuplicateRecord,
            yieldFn,
            periodicResumeStateWrites ? IndexAccessMethod::OnNKeysLoadedFn([this, opCtx, i] {
                _writeIndexStateInfoToContainer(opCtx, i);
            })
                                      : IndexAccessMethod::OnNKeysLoadedFn([]() {}),
            [this, shouldThrottleContainerWrites, &bytesSinceLastYield](int64_t keysWritten,
                                                                        int64_t bytesWritten) {
                {
                    std::lock_guard lk(_stateMutex);
                    _indexWriteStats.numKeysWrittenBulkLoad += keysWritten;
                    _indexWriteStats.numBytesWrittenBulkLoad += bytesWritten;
                }
                if (shouldThrottleContainerWrites) {
                    bytesSinceLastYield += bytesWritten;
                }
            },
            primaryDrivenIndexBuildLoadResumeStateWriteIntervalKeys.load(),
            (this->_containerWriteBehavior == ContainerWriteBehavior::kReplicate)
                ? primaryDrivenIndexBuildIndexInsertionBatchSize.load()
                : 1,
            (this->_containerWriteBehavior == ContainerWriteBehavior::kReplicate)
                ? primaryDrivenIndexBuildIndexInsertionBatchBytes.load()
                : std::numeric_limits<size_t>::max());

        if (!status.isOK()) {
            return status;
        }

        // Non-replicated sorters are kept because they're needed to persist resume state if the
        // build is interrupted.
        if (_containerWriteBehavior == ContainerWriteBehavior::kReplicate) {
            _indexes[i].bulk->releaseSorter();
        }
    }

    return Status::OK();
} catch (...) {
    return exceptionToStatus();
}

void MultiIndexBlock::_releaseReplicatedSorters() {
    if (_containerWriteBehavior != ContainerWriteBehavior::kReplicate) {
        return;
    }

    for (auto&& index : _indexes) {
        if (index.bulk) {
            index.bulk->releaseSorter();
        }
    }
}

void MultiIndexBlock::captureInitialDrainTails(OperationContext* opCtx,
                                               const CollectionPtr& collection) {
    invariant(!_buildIsCleanedUp);
    invariant(!shard_role_details::getLocker(opCtx)->inAWriteUnitOfWork());
    invariant(collection->uuid() == _collectionUUID);
    invariant(
        shard_role_details::getLocker(opCtx)->isCollectionLockedForMode(collection->ns(), MODE_IX));

    if (_initialDrainTailsCaptured) {
        return;
    }

    writeConflictRetry(opCtx, "capture side write drain tails", collection->ns(), [&] {
        for (auto&& index : _indexes) {
            if (auto interceptor =
                    index.block->getEntry(opCtx, collection)->indexBuildInterceptor()) {
                interceptor->captureInitialDrainTail(opCtx);
            }
        }
    });

    _initialDrainTailsCaptured = true;
}

Status MultiIndexBlock::drainBackgroundWrites(
    OperationContext* opCtx,
    RecoveryUnit::ReadSource readSource,
    IndexBuildInterceptor::DrainYieldPolicy drainYieldPolicy,
    IndexBuildInterceptor::DrainPhase drainPhase) {
    invariant(!_buildIsCleanedUp);
    invariant(!shard_role_details::getLocker(opCtx)->inAWriteUnitOfWork());

    // Background writes are drained three times (twice in MODE_IX without blocking writes and once
    // in MODE_X with blocking writes), so we may either be coming from the bulk load phase or be
    // already in the drain writes phase.
    invariant(_phase == IndexBuildPhaseEnum::kBulkLoad ||
                  _phase == IndexBuildPhaseEnum::kDrainWrites,
              idl::serialize(_phase));
    const bool firstDrain = _phase == IndexBuildPhaseEnum::kBulkLoad;
    _setPhase(IndexBuildPhaseEnum::kDrainWrites);

    ReadSourceScope readSourceScope(opCtx, readSource);

    // TODO(SERVER-103400): Investigate usage validity of CollectionPtr::CollectionPtr_UNSAFE
    CollectionPtr coll = CollectionPtr::CollectionPtr_UNSAFE(
        CollectionCatalog::get(opCtx)->lookupCollectionByUUID(opCtx, _collectionUUID.value()));
    coll.makeYieldable(opCtx, LockedCollectionYieldRestore(opCtx, coll));

    // Record the transition to the drain phase if the collection is non-empty or if the index build
    // was resumed from a prior phase. Rewrite both the IndexBuildMetadata and every per-index
    // IndexStateInfo since the metadata about the spilled data is no longer needed.
    if (firstDrain && _isResumable &&
        _containerWriteBehavior == ContainerWriteBehavior::kReplicate &&
        (_lastRecordIdInserted.has_value() || _wasResumed)) {
        _writeAllStateToContainer(opCtx);
    }

    if (drainPhase == IndexBuildInterceptor::DrainPhase::kBeforeReadiness) {
        captureInitialDrainTails(opCtx, coll);
    }

    // Drain side-writes table for each index. This only drains what is visible. Assuming intent
    // locks are held on the user collection, more writes can come in after this drain completes.
    // Callers are responsible for stopping writes by holding an S or X lock while draining before
    // completing the index build.
    for (size_t i = 0; i < _indexes.size(); i++) {
        auto interceptor = _indexes[i].block->getEntry(opCtx, coll)->indexBuildInterceptor();
        if (!interceptor)
            continue;

        // Track duplicates for later constraint checking for all index builds, except when
        // _ignoreUnique is set explicitly.
        auto trackDups = !_ignoreUnique ? IndexBuildInterceptor::TrackDuplicates::kTrack
                                        : IndexBuildInterceptor::TrackDuplicates::kNoTrack;

        // Multikey state a drained record carried lives only in the interceptor's memory, and the
        // record is deleted by the same transaction that applies it. Fold it into this build's
        // state and persist it in that transaction.
        auto onMultikeyPathsRecovered = [this, i](OperationContext* opCtx,
                                                  const MultikeyPaths& paths) -> Status {
            return _recordRecoveredMultikeyPaths(opCtx, i, paths);
        };

        // A committed nonempty drain batch is durable progress. Reset a pending resume count in
        // that batch's transaction.
        auto onDrainBatchApplied = [this](OperationContext* opCtx) -> Status {
            if (_isResumable && _containerWriteBehavior == ContainerWriteBehavior::kReplicate &&
                _resumeCountPending) {
                _upsertIndexBuildMetadata(opCtx);
            }
            return Status::OK();
        };

        // Update the number of keys and bytes written within a scope guard so that a drain which
        // throws part way through still contributes the batches it committed before throwing.
        const auto before = interceptor->getNumKeysAndBytesWritten();
        ON_BLOCK_EXIT([&, interceptor] {
            const auto after = interceptor->getNumKeysAndBytesWritten();
            std::lock_guard lk(_stateMutex);
            _indexWriteStats.numKeysWrittenSideWritesDrain +=
                after.keysWritten - before.keysWritten;
            _indexWriteStats.numBytesWrittenSideWritesDrain +=
                after.bytesWritten - before.bytesWritten;
        });

        auto status = interceptor->drainWritesIntoIndex(opCtx,
                                                        coll,
                                                        _indexes[i].block->getEntry(opCtx, coll),
                                                        _indexes[i].options,
                                                        onMultikeyPathsRecovered,
                                                        onDrainBatchApplied,
                                                        trackDups,
                                                        drainYieldPolicy,
                                                        drainPhase);
        if (!status.isOK()) {
            return status;
        }
    }
    return Status::OK();
}

Status MultiIndexBlock::retrySkippedRecords(OperationContext* opCtx,
                                            const CollectionPtr& collection,
                                            RetrySkippedRecordMode mode) {
    invariant(!_buildIsCleanedUp);
    for (size_t i = 0; i < _indexes.size(); i++) {
        auto* entry = _indexes[i].block->getEntry(opCtx, collection);
        auto interceptor = entry->indexBuildInterceptor();
        if (!interceptor)
            continue;

        // A retried record's keys go into the index while its multikey state goes only into the
        // tracker's memory, and the record itself is deleted by the same transaction, so that state
        // has to be persisted here as well.
        auto onMultikeyPathsRecovered = [this, i](OperationContext* opCtx,
                                                  const MultikeyPaths& paths) -> Status {
            return _recordRecoveredMultikeyPaths(opCtx, i, paths);
        };

        auto status = interceptor->retrySkippedRecords(
            opCtx, collection, entry, onMultikeyPathsRecovered, mode);
        if (!status.isOK()) {
            return status;
        }
    }
    return Status::OK();
}

Status MultiIndexBlock::checkConstraints(OperationContext* opCtx, const CollectionPtr& collection) {
    invariant(!_buildIsCleanedUp);

    // For each index that may be unique, check that no recorded duplicates still exist. This can
    // only check what is visible on the index. Callers are responsible for ensuring all writes to
    // the collection are visible.
    for (size_t i = 0; i < _indexes.size(); i++) {
        auto interceptor = _indexes[i].block->getEntry(opCtx, collection)->indexBuildInterceptor();
        if (!interceptor)
            continue;

        auto status = interceptor->checkDuplicateKeyConstraints(
            opCtx, collection, _indexes[i].block->getEntry(opCtx, collection));
        if (!status.isOK()) {
            return status;
        }
    }
    return Status::OK();
}

MultiIndexBlock::OnCreateEachFn MultiIndexBlock::kNoopOnCreateEachFn =
    +[](const BSONObj&, IndexCatalogEntry&, boost::optional<MultikeyPaths>&&) {
    };
MultiIndexBlock::OnCommitFn MultiIndexBlock::kNoopOnCommitFn =
    +[](const std::vector<boost::optional<MultikeyPaths>>&) {
    };

Status MultiIndexBlock::commit(OperationContext* opCtx,
                               Collection* collection,
                               OnCreateEachFn onCreateEach,
                               OnCommitFn onCommit) {
    invariant(!_buildIsCleanedUp);
    invariant(
        shard_role_details::getLocker(opCtx)->isCollectionLockedForMode(collection->ns(), MODE_X),
        str::stream() << "Collection " << collection->ns().toStringForErrorMsg() << " with UUID "
                      << collection->uuid() << " is holding the incorrect lock");

    // UUIDs are not guaranteed during startup because the check happens after indexes are rebuilt.
    if (_collectionUUID) {
        invariant(_collectionUUID.value() == collection->uuid());
    }

    auto replCoord = repl::ReplicationCoordinator::get(opCtx);
    const bool replSetAndNotPrimary = !replCoord->canAcceptWritesFor(opCtx, collection->ns());

    if (_timeseriesBucketContainsMixedSchemaData && !replSetAndNotPrimary) {
        LOGV2_DEBUG(6057701,
                    1,
                    "Aborting index build commit due to the earlier detection of mixed-schema data",
                    logAttrs(collection->ns()),
                    logAttrs(collection->uuid()));

        return {
            ErrorCodes::CannotCreateIndex,
            str::stream()
                << "Index build on collection '" << collection->ns().toStringForErrorMsg() << "' ("
                << collection->uuid()
                << ") failed due to the detection of mixed-schema data in the time-series buckets "
                   "collection. Starting as of v5.2, time-series measurement bucketing has been "
                   "modified to ensure that newly created time-series buckets do not contain "
                   "mixed-schema data. For details, see: "
                   "https://www.mongodb.com/docs/manual/core/timeseries/timeseries-limitations/"};
    }

    // Do not interfere with writing multikey information when committing index builds.
    ScopeGuard restartTracker(
        [this, opCtx] { MultikeyPathTracker::get(opCtx).startTrackingMultikeyPathInfo(); });
    if (!MultikeyPathTracker::get(opCtx).isTrackingMultikeyPathInfo()) {
        restartTracker.dismiss();
    }
    MultikeyPathTracker::get(opCtx).stopTrackingMultikeyPathInfo();

    std::vector<boost::optional<MultikeyPaths>> multikeys;
    multikeys.reserve(_indexes.size());

    for (auto& index : _indexes) {
        boost::optional<MultikeyPaths> paths;

        // Do this before calling success(), which unsets the interceptor pointer on the index
        // catalog entry. The interceptor will write multikey metadata keys into the index during
        // IndexBuildInterceptor::sideWrite, so we only need to pass the cached MultikeyPaths into
        // IndexCatalogEntry::setMultikey here.
        auto indexCatalogEntry = index.block->getWritableEntry(opCtx, collection);
        if (auto interceptor = indexCatalogEntry->indexBuildInterceptor()) {
            auto multikeyPaths = interceptor->getMultikeyPaths();
            if (multikeyPaths) {
                indexCatalogEntry->setMultikey(opCtx, collection, {}, multikeyPaths.value());
                paths = std::move(multikeyPaths);
            }

            multikeyPaths = interceptor->getSkippedRecordTracker().getMultikeyPaths();
            if (multikeyPaths) {
                indexCatalogEntry->setMultikey(opCtx, collection, {}, multikeyPaths.value());
                if (!paths) {
                    paths = std::move(multikeyPaths);
                } else {
                    MultikeyPathTracker::mergeMultikeyPaths(&*paths, *multikeyPaths);
                }
            }
        }

        index.block->success(opCtx, collection);

        // The bulk builder will track multikey information itself, and will write cached multikey
        // metadata keys into the index just before committing. We therefore only need to pass the
        // MultikeyPaths into IndexCatalogEntry::setMultikey here.
        const auto& bulkBuilder = index.bulk;
        if (bulkBuilder && bulkBuilder->isMultikey()) {
            indexCatalogEntry->setMultikey(opCtx, collection, {}, bulkBuilder->getMultikeyPaths());
            if (!paths) {
                paths = bulkBuilder->getMultikeyPaths();
            } else {
                MultikeyPathTracker::mergeMultikeyPaths(&*paths, bulkBuilder->getMultikeyPaths());
            }
        }

        multikeys.push_back(paths);
        onCreateEach(index.block->getSpec(), *indexCatalogEntry, std::move(paths));
    }

    onCommit(multikeys);

    // We can't update the 'timeseriesBucketsMayHaveMixedSchemaData' catalog entry flag here as it
    // requires the change to be driven by the router role. It means that subsequent index builds
    // and other systems needs to treat this collection as-if it contains mixed-schema data even if
    // it might not. We log a warning that can be used to initiate changing the flag. Note: just
    // because this node doesn't contain mixed-schema it doesn't mean that other shards can't have
    // mixed schema data. This flag needs to be consistent across the shards.
    if (_containsIndexBuildOnTimeseriesMeasurement && !_timeseriesBucketContainsMixedSchemaData) {
        auto mixedSchemaState = collection->getTimeseriesMixedSchemaBucketsState();
        invariant(mixedSchemaState.isValid());

        if (mixedSchemaState.mustConsiderMixedSchemaBucketsInReads()) {
            LOGV2_WARNING(9301400,
                          "Index build finished for time-series collection marked as containing "
                          "mixed schema buckets without detecting any buckets with mixed schema.");
        }
    }

    auto& collectionQueryInfo = CollectionQueryInfo::get(collection);
    collectionQueryInfo.clearQueryCache(opCtx, collection);
    if (feature_flags::gFeatureFlagPathArrayness.isEnabled()) {
        collectionQueryInfo.rebuildPathArrayness(opCtx, collection);
    }
    join_ordering::bumpCollectionVersionForDDL(collection);
    shard_role_details::getRecoveryUnit(opCtx)->onCommit(
        [this](OperationContext* opCtx, boost::optional<Timestamp> ts) {
            _buildIsCleanedUp = true;
            StorageEngine::DropTime dropTime = ts && !ts->isNull()
                ? StorageEngine::DropTime{StorageEngine::StableTimestamp{*ts}}
                : StorageEngine::DropTime{StorageEngine::Immediate{}};
            if (_resumeStateTempRecordStore) {
                _resumeStateTempRecordStore->drop(opCtx, dropTime);
            }
            for (auto& index : _indexes) {
                index.block->dropTemporaryTables(opCtx, dropTime);
            }
        });

    return Status::OK();
}

bool MultiIndexBlock::isBackgroundBuilding() const {
    return _method == IndexBuildMethodEnum::kHybrid ||
        _method == IndexBuildMethodEnum::kPrimaryDriven;
}

void MultiIndexBlock::setIndexBuildMethod(IndexBuildMethodEnum indexBuildMethod) {
    std::lock_guard lk(_stateMutex);
    _method = indexBuildMethod;
}

IndexBuildPhaseEnum MultiIndexBlock::_setPhase(IndexBuildPhaseEnum phase) {
    std::lock_guard lk(_stateMutex);
    return std::exchange(_phase, phase);
}

void MultiIndexBlock::setContainerWriteBehavior(ContainerWriteBehavior containerWriteBehavior) {
    _containerWriteBehavior = containerWriteBehavior;
}

void MultiIndexBlock::setIsResumable(bool isResumable) {
    _isResumable = isResumable;
}

void MultiIndexBlock::appendBuildInfo(BSONObjBuilder* builder) const {
    std::lock_guard lk(_stateMutex);
    builder->append("method", idl::serialize(_method));
    builder->append("phase", static_cast<int>(_phase));
    builder->append("phaseStr", idl::serialize(_phase));
}

void MultiIndexBlock::persistResumeState(OperationContext* opCtx, const CollectionPtr& collection) {
    if (!_isResumable) {
        return;
    }

    invariant(!_buildIsCleanedUp);
    invariant(_buildUUID);

    // When replicating container writes, the index build metadata is written periodically so
    // nothing to do here.
    if (_containerWriteBehavior == ContainerWriteBehavior::kDoNotReplicate) {
        _writeStateToDisk(opCtx);
    }
}

void MultiIndexBlock::abortWithoutCleanup(OperationContext* opCtx,
                                          const CollectionPtr& collection) {
    invariant(!_buildIsCleanedUp);

    if (_isResumable) {
        invariant(_buildUUID && collection);
        // Aborting without cleanup is done during shutdown. At this point the operation context is
        // killed, but acquiring locks must succeed.
        UninterruptibleLockGuard noInterrupt(opCtx);  // NOLINT.
        // Lock if it's not already locked, to ensure storage engine cannot be destructed out from
        // underneath us.
        boost::optional<Lock::GlobalLock> lk;
        if (!shard_role_details::getLocker(opCtx)->isWriteLocked()) {
            lk.emplace(opCtx,
                       MODE_IX,
                       Lock::GlobalLockOptions{
                           .explicitIntent = rss::consensus::IntentRegistry::Intent::LocalWrite});
        }

        for (auto& index : _indexes) {
            index.block->createDeferredTables(opCtx);
        }

        // When replicating container writes, the index build metadata is written periodically so
        // nothing to do here.
        if (_containerWriteBehavior == ContainerWriteBehavior::kDoNotReplicate) {
            _writeStateToDisk(opCtx);
        }
    }

    _buildIsCleanedUp = true;
}

void MultiIndexBlock::_writeStateToDisk(OperationContext* opCtx) {
    auto& rs = _resumeStateTempRecordStore->getOrCreateTable(opCtx);
    auto obj = _constructStateObject();

    WriteUnitOfWork wuow(opCtx);

    auto truncateStatus = rs.truncate(opCtx, *shard_role_details::getRecoveryUnit(opCtx));
    if (!truncateStatus.isOK()) {
        LOGV2_ERROR(11231501,
                    "Index build: failed to truncate temporary record store for resumable state",
                    "buildUUID"_attr = _buildUUID,
                    "collectionUUID"_attr = _collectionUUID,
                    "details"_attr = obj,
                    "error"_attr = truncateStatus);
        dassert(truncateStatus,
                str::stream() << "Failed to write resumable index build state to disk. UUID: "
                              << _buildUUID);
        return;
    }

    auto insertStatus = rs.insertRecord(opCtx,
                                        *shard_role_details::getRecoveryUnit(opCtx),
                                        obj.objdata(),
                                        obj.objsize(),
                                        Timestamp());
    if (!insertStatus.isOK()) {
        LOGV2_ERROR(4841501,
                    "Index build: failed to write resumable state to disk",
                    "buildUUID"_attr = _buildUUID,
                    "collectionUUID"_attr = _collectionUUID,
                    "details"_attr = obj,
                    "error"_attr = insertStatus.getStatus());
        dassert(insertStatus,
                str::stream() << "Failed to write resumable index build state to disk. UUID: "
                              << _buildUUID);
        return;
    }

    wuow.commit();

    LOGV2(4841502,
          "Index build: wrote resumable state to disk",
          "buildUUID"_attr = _buildUUID,
          "collectionUUID"_attr = _collectionUUID,
          "details"_attr = obj);
}

void MultiIndexBlock::_upsertIntoContainer(OperationContext* opCtx,
                                           int64_t key,
                                           const BSONObj& obj) const {
    auto& rs = _resumeStateTempRecordStore->getTableOrThrow();
    invariant(rs.keyFormat() == KeyFormat::Long);
    IntegerKeyedContainer& container =
        std::get<std::reference_wrapper<IntegerKeyedContainer>>(rs.getContainer()).get();
    auto& ru = *shard_role_details::getRecoveryUnit(opCtx);

    std::span<const char> value(obj.objdata(), obj.objsize());
    auto status = container.getCursor(ru)->find(key).has_value()
        ? container_write::update(opCtx, ru, container, key, value)
        : container_write::insert(opCtx, ru, container, key, value);
    massertStatusOK(status.withContext(
        str::stream() << "Index build: failed to write resumable state via container write. "
                      << "buildUUID: " << _buildUUID << ", collectionUUID: " << _collectionUUID
                      << ", key: " << key << ", details: " << obj.toString()));
}

BSONObj MultiIndexBlock::_upsertIndexBuildMetadata(OperationContext* opCtx) {
    auto obj = _buildIndexBuildMetadata().toBSON();
    _upsertIntoContainer(opCtx, index_builds::primary_driven::metadataKey, obj);
    if (_resumeCountPending) {
        shard_role_details::getRecoveryUnit(opCtx)->onCommit(
            [this](OperationContext*, boost::optional<Timestamp>) { _resumeCountPending = false; });
    }
    return obj;
}

void MultiIndexBlock::_writeIndexBuildMetadataToContainer(OperationContext* opCtx) {
    if (!_isResumable || _containerWriteBehavior != ContainerWriteBehavior::kReplicate) {
        return;
    }

    auto obj = writeConflictRetry(
        opCtx, "writeIndexBuildMetadataToContainer", NamespaceString::kEmpty, [&] {
            WriteUnitOfWork wuow(opCtx);
            auto metadata = _upsertIndexBuildMetadata(opCtx);
            wuow.commit();
            return metadata;
        });

    LOGV2_DEBUG(12558700,
                1,
                "Index build: wrote IndexBuildMetadata to container for resumability",
                "buildUUID"_attr = _buildUUID,
                "collectionUUID"_attr = _collectionUUID,
                "details"_attr = obj);
}

void MultiIndexBlock::_writeIndexStateInfoToContainer(OperationContext* opCtx, size_t index) {
    if (!_isResumable || _containerWriteBehavior != ContainerWriteBehavior::kReplicate) {
        return;
    }
    writeConflictRetry(opCtx, "writeIndexStateInfoToContainer", NamespaceString::kEmpty, [&] {
        WriteUnitOfWork wuow(opCtx);
        _upsertIndexStateInfo(opCtx, index);
        wuow.commit();
    });
}

void MultiIndexBlock::_upsertIndexStateInfo(OperationContext* opCtx, size_t index) {
    invariant(index < _indexes.size());

    auto obj = _buildIndexStateInfo(_indexes[index]).toBSON();
    auto key = index_builds::primary_driven::metadataKey + static_cast<int64_t>(index) + 1;
    _upsertIntoContainer(opCtx, key, obj);
    if (_resumeCountPending) {
        _upsertIndexBuildMetadata(opCtx);
    }

    LOGV2_DEBUG(12558701,
                1,
                "Index build: wrote IndexStateInfo to container for resumability",
                "buildUUID"_attr = _buildUUID,
                "collectionUUID"_attr = _collectionUUID,
                "index"_attr = index,
                "details"_attr = obj);
}

void MultiIndexBlock::_writeAllStateToContainer(OperationContext* opCtx) {
    if (!_isResumable || _containerWriteBehavior != ContainerWriteBehavior::kReplicate) {
        return;
    }

    auto metadataObj =
        writeConflictRetry(opCtx, "writeAllIndexBuildState", NamespaceString::kEmpty, [&] {
            // Group all records into a single replicated transaction so secondaries apply the
            // writes atomically.
            WriteUnitOfWork wuow(opCtx, WriteUnitOfWork::atomicGroup);
            auto metadata = _upsertIndexBuildMetadata(opCtx);
            for (size_t i = 0; i < _indexes.size(); ++i) {
                _upsertIntoContainer(opCtx,
                                     index_builds::primary_driven::metadataKey +
                                         static_cast<int64_t>(i) + 1,
                                     _buildIndexStateInfo(_indexes[i]).toBSON());
            }
            wuow.commit();
            return metadata;
        });

    LOGV2_DEBUG(12558702,
                1,
                "Index build: wrote IndexBuildMetadata and IndexStateInfo for all indexes to "
                "container for resumability",
                "buildUUID"_attr = _buildUUID,
                "collectionUUID"_attr = _collectionUUID,
                "numIndexes"_attr = _indexes.size(),
                "details"_attr = metadataObj);
}

Status MultiIndexBlock::_recordRecoveredMultikeyPaths(OperationContext* opCtx,
                                                      size_t index,
                                                      const MultikeyPaths& paths) {
    invariant(index < _indexes.size());

    _indexes[index].drainedMultikey = true;
    if (!paths.empty()) {
        if (_indexes[index].drainedMultikeyPaths.empty()) {
            _indexes[index].drainedMultikeyPaths = paths;
        } else {
            MultikeyPathTracker::mergeMultikeyPaths(&_indexes[index].drainedMultikeyPaths, paths);
        }
    }

    if (!_isResumable || _containerWriteBehavior != ContainerWriteBehavior::kReplicate) {
        return Status::OK();
    }

    _upsertIndexStateInfo(opCtx, index);
    return Status::OK();
}

IndexBuildMetadata MultiIndexBlock::_buildIndexBuildMetadata() const {
    IndexBuildMetadata metadata;
    metadata.setBuildUUID(*_buildUUID);
    metadata.setPhase(_phase);

    if (_collectionUUID) {
        metadata.setCollectionUUID(*_collectionUUID);
    }

    return metadata;
}

IndexStateInfo MultiIndexBlock::_buildIndexStateInfo(const IndexToBuild& index) const {
    IndexStateInfo indexStateInfo;

    if (_phase != IndexBuildPhaseEnum::kDrainWrites) {
        switch (_containerWriteBehavior) {
            case ContainerWriteBehavior::kDoNotReplicate: {
                // Persist the data to disk so that we see all of the data that has been inserted
                // into the Sorter.
                indexStateInfo = index.bulk->persistDataForShutdown();
                break;
            }
            case ContainerWriteBehavior::kReplicate: {
                // When replicating container writes, the persisted state is written via a callback
                // that is run when a spill occurs. So, we can simply get persisted state without
                // forcing another spill.
                indexStateInfo = index.bulk->getPersistedState();
                break;
            }
        }
    }

    if (_phase == IndexBuildPhaseEnum::kCollectionScan) {
        indexStateInfo.setLastSpilledRecordId(index.lastSpilledRecordId);
    }

    auto& indexBuildInfo = index.block->getIndexBuildInfo();
    indexStateInfo.setSideWritesTable(*indexBuildInfo.sideWritesIdent);
    indexStateInfo.setSkippedRecordTrackerTable(*indexBuildInfo.skippedRecordsIdent);
    // For compatibility with v8.0, the constraintViolationsIdent is not persisted in the resume
    // state if the index is not unique given that version used to check explicitly for this case
    // and fail otherwise.
    if (index.block->getSpec()["unique"].trueValue()) {
        if (auto& duplicateKeyTrackerIdent = indexBuildInfo.constraintViolationsIdent) {
            indexStateInfo.setDuplicateKeyTrackerTable(*duplicateKeyTrackerIdent);
        }
    }

    indexStateInfo.setSpec(index.block->getSpec());
    indexStateInfo.setIsMultikey(index.bulk->isMultikey() || index.drainedMultikey);

    // The bulk builder only knows the multikey state the collection scan found; fold in anything
    // recovered from drained side writes.
    MultikeyPaths paths = index.bulk->getMultikeyPaths();
    if (!index.drainedMultikeyPaths.empty()) {
        if (paths.empty()) {
            // `mergeMultikeyPaths` requires both inputs to have the same shape, and an empty
            // vector means the index does not track paths at all.
            paths = index.drainedMultikeyPaths;
        } else {
            MultikeyPathTracker::mergeMultikeyPaths(&paths, index.drainedMultikeyPaths);
        }
    }

    std::vector<MultikeyPath> multikeyPaths;
    for (const auto& multikeyPath : paths) {
        MultikeyPath multikeyPathObj;
        std::vector<int32_t> multikeyComponents;
        for (const auto& multikeyComponent : multikeyPath) {
            multikeyComponents.emplace_back(multikeyComponent);
        }
        multikeyPathObj.setMultikeyComponents(std::move(multikeyComponents));
        multikeyPaths.emplace_back(std::move(multikeyPathObj));
    }
    indexStateInfo.setMultikeyPaths(std::move(multikeyPaths));

    return indexStateInfo;
}

BSONObj MultiIndexBlock::_constructStateObject() const {
    ResumeIndexInfo resumeIndexInfo;
    resumeIndexInfo.setMetadata(_buildIndexBuildMetadata());

    if (_phase == IndexBuildPhaseEnum::kCollectionScan && _lastRecordIdInserted) {
        resumeIndexInfo.setCollectionScanPosition(_lastRecordIdInserted);
    }

    std::vector<IndexStateInfo> indexInfos;
    indexInfos.reserve(_indexes.size());
    for (const auto& index : _indexes) {
        indexInfos.emplace_back(_buildIndexStateInfo(index));
    }
    resumeIndexInfo.setIndexes(std::move(indexInfos));

    return resumeIndexInfo.toBSON();
}

Status MultiIndexBlock::_failPointHangDuringBuild(OperationContext* opCtx,
                                                  FailPoint* fp,
                                                  std::string_view where,
                                                  const BSONObj& doc,
                                                  unsigned long long iteration) const {
    try {
        fp->executeIf(
            [=, this, &doc](const BSONObj& data) {
                LOGV2(20386,
                      "Hanging index build during collection scan phase",
                      "where"_attr = where,
                      "doc"_attr = doc,
                      "iteration"_attr = iteration,
                      "buildUUID"_attr = _buildUUID);

                fp->pauseWhileSet(opCtx);
            },
            [&doc, iteration, buildUUID = _buildUUID](const BSONObj& data) {
                if (data.hasField("fieldsToMatch")) {
                    auto fieldsToMatch = data.getObjectField("fieldsToMatch");
                    return std::all_of(
                        fieldsToMatch.begin(), fieldsToMatch.end(), [&doc](const auto& elem) {
                            return SimpleBSONElementComparator::kInstance.evaluate(
                                elem == doc[elem.fieldName()]);
                        });
                }

                if (!buildUUID)
                    return false;

                auto buildUUIDs = data.getObjectField("buildUUIDs");
                return iteration ==
                    static_cast<unsigned long long>(data["iteration"].numberLong()) &&
                    std::any_of(buildUUIDs.begin(),
                                buildUUIDs.end(),
                                [buildUUID = *buildUUID](const auto& elem) {
                                    return UUID::parse(elem.String()) == buildUUID;
                                });
            });
    } catch (const DBException& ex) {
        return ex.toStatus(str::stream() << "Interrupted failpoint " << fp->getName());
    }

    return Status::OK();
}
}  // namespace mongo
