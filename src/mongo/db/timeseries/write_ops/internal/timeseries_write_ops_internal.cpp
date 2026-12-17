// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/timeseries/write_ops/internal/timeseries_write_ops_internal.h"

#include "mongo/db/collection_crud/collection_write_path.h"
#include "mongo/db/index_builds/primary_driven/enabled.h"
#include "mongo/db/profile_settings.h"
#include "mongo/db/query/write_ops/write_ops.h"
#include "mongo/db/query/write_ops/write_ops_exec_util.h"
#include "mongo/db/shard_role/shard_catalog/document_validation.h"
#include "mongo/db/shard_role/shard_catalog/operation_sharding_state.h"
#include "mongo/db/shard_role/shard_role.h"
#include "mongo/db/storage/kv/kv_engine.h"
#include "mongo/db/storage/storage_parameters_gen.h"
#include "mongo/db/timeseries/bucket_catalog/global_bucket_catalog.h"
#include "mongo/db/timeseries/bucket_catalog/write_batch.h"
#include "mongo/db/timeseries/bucket_compression.h"
#include "mongo/db/timeseries/bucket_compression_failure.h"
#include "mongo/db/timeseries/catalog_helper.h"
#include "mongo/db/timeseries/collection_pre_conditions_util.h"
#include "mongo/db/timeseries/timeseries_constants.h"
#include "mongo/db/timeseries/timeseries_gen.h"
#include "mongo/db/timeseries/timeseries_options.h"
#include "mongo/db/timeseries/timeseries_write_util.h"
#include "mongo/db/timeseries/write_ops/timeseries_write_ops_utils.h"
#include "mongo/db/timeseries/write_ops/timeseries_write_ops_utils_internal.h"
#include "mongo/db/transaction/retryable_writes_stats.h"
#include "mongo/db/transaction/transaction_participant.h"
#include "mongo/db/update/update_oplog_entry_serialization.h"
#include "mongo/logv2/log.h"

#include <algorithm>
#include <string_view>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kStorage

namespace mongo::timeseries::write_ops::internal {

namespace {
using namespace std::literals::string_view_literals;

MONGO_FAIL_POINT_DEFINE(failAtomicTimeseriesWrites);
// TODO(SERVER-116453): Remove failpoint
MONGO_FAIL_POINT_DEFINE(failCollectionAcquisition);
MONGO_FAIL_POINT_DEFINE(failUnorderedTimeseriesInsert);
MONGO_FAIL_POINT_DEFINE(hangInsertIntoBucketCatalogBeforeCheckingTimeseriesCollection);
MONGO_FAIL_POINT_DEFINE(hangCommitTimeseriesBucketBeforeCheckingTimeseriesCollection);
MONGO_FAIL_POINT_DEFINE(hangCommitTimeseriesBucketsAtomicallyBeforeCheckingTimeseriesCollection);
MONGO_FAIL_POINT_DEFINE(hangTimeseriesInsertBeforeCommit);
MONGO_FAIL_POINT_DEFINE(hangTimeseriesInsertBeforeWrite);

static constexpr auto errorAcquiringCollectionReason{"Error acquiring collection."sv};

using TimeseriesBatches =
    std::vector<std::pair<std::shared_ptr<bucket_catalog::WriteBatch>, size_t>>;

struct TimeseriesSingleWriteResult {
    StatusWith<SingleWriteResult> result;
    bool canContinue = true;
};

enum class StageWritesStatus {
    kSuccess,
    kContainsRetry,
    kCollectionAcquisitionError,
    kStagingError,
};

bool isTimeseriesWriteRetryable(OperationContext* opCtx) {
    return (opCtx->getTxnNumber() && !opCtx->inMultiDocumentTransaction());
}

bool isStaleRouterInfoError(const DBException& ex) {
    const bool causedByFailpoint =
        failCollectionAcquisition.shouldFail() && ex.code() == ErrorCodes::FailPointEnabled;
    return causedByFailpoint || ex.code() == ErrorCodes::StaleDbVersion ||
        ErrorCodes::isStaleShardVersionError(ex);
}

inline uint64_t getStorageCacheSizeBytes(OperationContext* opCtx) {
    return opCtx->getServiceContext()->getStorageEngine()->getEngine()->getCacheSizeMB() * 1024 *
        1024;
}

inline void populateError(OperationContext* opCtx,
                          size_t index,
                          Status errorStatus,
                          std::vector<mongo::write_ops::WriteError>* errors) {
    if (auto error = write_ops_exec::generateError(opCtx, errorStatus, index, errors->size())) {
        invariant(errorStatus.code() != ErrorCodes::WriteConflict);
        errors->emplace_back(std::move(*error));
    }
}

/**
 * Retrieves the opTime and electionId according to the current replication mode.
 */
void getOpTimeAndElectionId(OperationContext* opCtx,
                            boost::optional<repl::OpTime>* opTime,
                            boost::optional<OID>* electionId) {
    auto* replCoord = repl::ReplicationCoordinator::get(opCtx->getServiceContext());
    const auto isReplSet = replCoord->getSettings().isReplSet();

    *opTime = isReplSet
        ? boost::make_optional(repl::ReplClientInfo::forClient(opCtx->getClient()).getLastOp())
        : boost::none;
    *electionId = isReplSet ? boost::make_optional(replCoord->getElectionId()) : boost::none;
}

TimeseriesSingleWriteResult getTimeseriesSingleWriteResult(
    write_ops_exec::WriteResult&& reply, const mongo::write_ops::InsertCommandRequest& request) {
    invariant(reply.results.size() == 1,
              str::stream() << "Unexpected number of results (" << reply.results.size()
                            << ") for insert on time-series collection "
                            << internal::ns(request).toStringForErrorMsg());

    return {std::move(reply.results[0]), reply.canContinue};
}

boost::optional<std::pair<Status, bool>> checkFailUnorderedTimeseriesInsertFailPoint(
    const bucket_catalog::BucketMetadata& metadata) {
    bool canContinue = true;
    if (MONGO_unlikely(failUnorderedTimeseriesInsert.shouldFail(
            [&metadata, &canContinue](const BSONObj& data) {
                BSONElementComparator comp(BSONElementComparator::FieldNamesMode::kIgnore, nullptr);
                if (auto continueElem = data["canContinue"]) {
                    canContinue = data["canContinue"].trueValue();
                }
                return comp.compare(data["metadata"], metadata.element()) == 0;
            }))) {
        return std::make_pair(Status(ErrorCodes::FailPointEnabled,
                                     "Failed unordered time-series insert due to "
                                     "failUnorderedTimeseriesInsert fail point"),
                              canContinue);
    }
    return boost::none;
}

/**
 * Returns true if we are both performing retryable time-series writes and there is at least one
 * measurement in the request's batch of measurements that has already been executed. Returns false
 * otherwise.
 */
bool batchContainsExecutedStatements(OperationContext* opCtx,
                                     const mongo::write_ops::InsertCommandRequest& request,
                                     size_t start,
                                     size_t numDocs) {
    if (isTimeseriesWriteRetryable(opCtx)) {
        auto txnParticipant = TransactionParticipant::get(opCtx);
        for (size_t index = 0; index < numDocs; index++) {
            auto stmtId = getStmtIdForWriteAt(request, start + index);
            if (txnParticipant.checkStatementExecuted(opCtx, stmtId)) {
                return true;
            }
        }
    }
    return false;
}

/**
 * Populates 'filteredBatch' and 'filteredIndices' with only the measurements (and corresponding
 * indices) in request's batch of measurements that have not been already executed.
 */
void filterOutExecutedMeasurements(OperationContext* opCtx,
                                   const mongo::write_ops::InsertCommandRequest& request,
                                   size_t startIndex,
                                   size_t numDocsToStage,
                                   const std::vector<size_t>& indices,
                                   std::vector<BSONObj>& filteredBatch,
                                   std::vector<size_t>& filteredIndices) {
    auto& originalUserMeasurementBatch = request.getDocuments();
    std::function<void(size_t)> filterOutExecutedMeasurement = [&](size_t index) {
        invariant(index < request.getDocuments().size());
        auto stmtId = getStmtIdForWriteAt(request, index);
        const auto timestampIfAlreadyExecuted =
            TransactionParticipant::get(opCtx).checkStatementExecutedAndGetWallClockTime(opCtx,
                                                                                         stmtId);
        if (!timestampIfAlreadyExecuted) {
            filteredBatch.emplace_back(originalUserMeasurementBatch.at(index));
            filteredIndices.emplace_back(index);
        } else {
            RetryableWritesStats::get(opCtx)->incrementRetriedStatementsCount();
            RetryableWritesStats::get(opCtx)->recordRetriedWriteDelay(
                opCtx->fastClockSource().now() - *timestampIfAlreadyExecuted);
        }
    };
    std::function<void(size_t)> filterOutSuccessfullyInsertedMeasurement = [&](size_t index) {
        invariant(index < request.getDocuments().size());
        filteredBatch.emplace_back(originalUserMeasurementBatch.at(index));
        filteredIndices.emplace_back(index);
    };

    auto filterMeasurement = (isTimeseriesWriteRetryable(opCtx))
        ? filterOutExecutedMeasurement
        : filterOutSuccessfullyInsertedMeasurement;

    if (!indices.empty()) {
        std::for_each(indices.begin(), indices.end(), filterMeasurement);
    } else {
        for (size_t index = startIndex; index < startIndex + numDocsToStage; index++) {
            filterMeasurement(index);
        }
    }
}

/**
 * Writes a new time-series bucket to storage.
 */
TimeseriesSingleWriteResult performTimeseriesInsertFromBatch(
    OperationContext* opCtx,
    const NamespaceString& nss,
    const CollectionPreConditions& preConditions,
    const mongo::write_ops::InsertCommandRequest& request,
    std::shared_ptr<bucket_catalog::WriteBatch> batch) {
    if (auto status = checkFailUnorderedTimeseriesInsertFailPoint(batch->bucketKey.metadata)) {
        return {status->first, status->second};
    }

    // The schema validation configured in the bucket collection is intended for direct
    // operations by end users and is not applicable here.
    DisableDocumentValidationForInternalOp disableDocumentValidation{opCtx};

    return getTimeseriesSingleWriteResult(
        write_ops_exec::performInserts(
            opCtx,
            write_ops_utils::makeTimeseriesInsertOpFromBatch(opCtx, batch, nss),
            preConditions,
            OperationSource::kTimeseriesInsert),
        request);
}

/**
 * Persists an update to storage of an existing time-series bucket.
 */
TimeseriesSingleWriteResult performTimeseriesUpdate(
    OperationContext* opCtx,
    const CollectionPreConditions& preConditions,
    const bucket_catalog::BucketMetadata& metadata,
    const mongo::write_ops::UpdateCommandRequest& op,
    const mongo::write_ops::InsertCommandRequest& request) {
    if (auto status = checkFailUnorderedTimeseriesInsertFailPoint(metadata)) {
        return {status->first, status->second};
    }

    // The schema validation configured in the bucket collection is intended for direct
    // operations by end users and is not applicable here.
    DisableDocumentValidationForInternalOp disableDocumentValidation{opCtx};

    return getTimeseriesSingleWriteResult(
        write_ops_exec::performUpdates(
            opCtx, op, preConditions, OperationSource::kTimeseriesInsert),
        request);
}

CollectionAcquisition acquireAndValidateBucketsCollection(
    OperationContext* opCtx,
    const CollectionPreConditions& preConditions,
    CollectionAcquisitionRequest acquisitionReq,
    LockMode lockMode) {
    // TODO(SERVER-116453): Remove failpoint
    massert(ErrorCodes::FailPointEnabled,
            "Failed acquireAndValidateBucketsCollection due to "
            "failCollectionAcquisition fail point",
            !failCollectionAcquisition.shouldFail());
    auto bucketsAcq = preConditions.acquireCollectionAndCheck(opCtx, acquisitionReq, lockMode);
    timeseries::assertTimeseriesBucketsCollection(bucketsAcq.getCollectionPtr().get());
    return bucketsAcq;
}

/**
 * Throws if compression fails for any reason.
 */
void compressUncompressedBucketOnReopen(OperationContext* opCtx,
                                        const bucket_catalog::BucketId& bucketId,
                                        const NamespaceString& nss,
                                        std::string_view timeFieldName) {
    bool validateCompression = gValidateTimeseriesCompression.load();

    auto bucketCompressionFunc = [&](const BSONObj& bucketDoc) -> boost::optional<BSONObj> {
        auto compressed =
            timeseries::compressBucket(bucketDoc, timeFieldName, nss, validateCompression);

        if (!compressed.compressedBucket) {
            uassert(timeseries::BucketCompressionFailure(
                        bucketId.collectionUUID, bucketId.oid, bucketId.keySignature),
                    "Time-series compression failed on reopened bucket",
                    compressed.compressedBucket);
        }

        return compressed.compressedBucket;
    };

    mongo::write_ops::UpdateModification u(std::move(bucketCompressionFunc));
    mongo::write_ops::UpdateOpEntry update(BSON("_id" << bucketId.oid), std::move(u));
    invariant(!update.getMulti(), bucketId.oid.toString());
    invariant(!update.getUpsert(), bucketId.oid.toString());

    mongo::write_ops::UpdateCommandRequest compressionOp(nss, {update});
    mongo::write_ops::WriteCommandRequestBase base;

    // Timeseries compression operation is not a user operation and should not use a
    // statement id from any user op. Set to Uninitialized to bypass.
    base.setStmtIds(std::vector<StmtId>{kUninitializedStmtId});
    compressionOp.setWriteCommandRequestBase(std::move(base));
    auto result = write_ops_exec::performUpdates(
        opCtx, compressionOp, /*preConditions=*/boost::none, OperationSource::kTimeseriesInsert);
    invariant(result.results.size() == 1,
              str::stream() << "Unexpected number of results (" << result.results.size()
                            << ") for update on time-series collection "
                            << nss.toStringForErrorMsg());
}

// For sharded time-series collections, we need to use the granularity from the config
// server (through shard filtering information) as the source of truth for the current
// granularity value, due to the possible inconsistency in the process of granularity
// updates.
void rebuildOptionsWithGranularityFromConfigServer(OperationContext* opCtx,
                                                   const NamespaceString& bucketsNs,
                                                   TimeseriesOptions& timeSeriesOptions) {
    auto collDesc = CollectionShardingState::assertCollectionLockedAndAcquire(opCtx, bucketsNs)
                        ->getCollectionDescription(opCtx);
    if (collDesc.isSharded()) {
        tassert(6102801,
                "Sharded time-series buckets collection is missing time-series fields",
                collDesc.getTimeseriesFields());
        auto granularity = collDesc.getTimeseriesFields()->getGranularity();
        auto bucketMaxSpanSeconds = collDesc.getTimeseriesFields()->getBucketMaxSpanSeconds();

        if (granularity) {
            timeSeriesOptions.setGranularity(granularity.get());
            timeSeriesOptions.setBucketMaxSpanSeconds(
                timeseries::getMaxSpanSecondsFromGranularity(*granularity));
            timeSeriesOptions.setBucketRoundingSeconds(
                timeseries::getBucketRoundingSecondsFromGranularity(*granularity));
        } else if (!bucketMaxSpanSeconds) {
            timeSeriesOptions.setGranularity(BucketGranularityEnum::Seconds);
            timeSeriesOptions.setBucketMaxSpanSeconds(
                timeseries::getMaxSpanSecondsFromGranularity(*timeSeriesOptions.getGranularity()));
            timeSeriesOptions.setBucketRoundingSeconds(
                timeseries::getBucketRoundingSecondsFromGranularity(
                    *timeSeriesOptions.getGranularity()));
        } else {
            invariant(bucketMaxSpanSeconds);
            timeSeriesOptions.setBucketMaxSpanSeconds(bucketMaxSpanSeconds);

            auto bucketRoundingSeconds = collDesc.getTimeseriesFields()->getBucketRoundingSeconds();
            invariant(bucketRoundingSeconds);
            timeSeriesOptions.setBucketRoundingSeconds(bucketRoundingSeconds);
        }
    }
}

/**
 * Commits 'batches' as a single atomic write. Returns the failure reason, if any, and leaves the
 * uncommitted batches registered in their buckets for the caller's cleanup to abort; batches that
 * were committed successfully are reset, so the caller's cleanup skips them.
 */
Status commitTimeseriesBucketsAtomically(OperationContext* opCtx,
                                         const mongo::write_ops::InsertCommandRequest& request,
                                         const CollectionPreConditions& preConditions,
                                         bucket_catalog::TimeseriesWriteBatches& batches,
                                         boost::optional<repl::OpTime>* opTime,
                                         boost::optional<OID>* electionId) {
    hangCommitTimeseriesBucketsAtomicallyBeforeCheckingTimeseriesCollection.pauseWhileSet();

    auto& bucketCatalog = bucket_catalog::GlobalBucketCatalog::get(opCtx->getServiceContext());

    if (batches.empty()) {
        return Status::OK();
    }

    bucket_catalog::sortBatchesForCommit(batches);

    try {
        std::vector<mongo::write_ops::InsertCommandRequest> insertOps;
        std::vector<mongo::write_ops::UpdateCommandRequest> updateOps;

        // Explicitly hold a reference to the CollectionCatalog, such that the corresponding
        // Collection instances remain valid, and the collator is not invalidated.
        std::shared_ptr<const CollectionCatalog> catalog;
        NamespaceString nss;
        const CollatorInterface* collator = nullptr;

        try {
            // TODO SERVER-122139: This code has a race condition with concurrent collection catalog
            // operations. The returned collection may be an opened collection since it's taken with
            // a MODE_IS locking mode, therefore it ends up becoming a lock-free operation. This can
            // result in a use-after-free error. We temporarily exclude this in order to make
            // testing happy, but it should nonetheless be fixed.
            ExcludeTestOnlyCollectionInstantiation exclusion(opCtx);

            // The associated collection must be acquired before we check for the presence of
            // buckets collection. This ensures that a potential ShardVersion mismatch can be
            // detected, before checking for other errors. Moreover, since e.g. 'prepareCommit()'
            // might block waiting for other batches to complete, limiting the scope of the
            // collectionAcquisition is necessary to prevent deadlocks due to ticket exhaustion.
            const auto bucketsAq = acquireAndValidateBucketsCollection(
                opCtx,
                preConditions,
                CollectionAcquisitionRequest::fromOpCtx(
                    opCtx, internal::ns(request), AcquisitionPrerequisites::kRead),
                MODE_IS);

            // We want to ensure that the catalog instance after the scope of the acquisition is the
            // same as before the acquisition. Acquiring the collection involves stashing the
            // current catalog instance, so assigning the catalog in scope of the try block ensures
            // that we have a consistent catalog with the acquisition.
            catalog = CollectionCatalog::get(opCtx);

            nss = bucketsAq.nss();
            collator = bucketsAq.getCollectionPtr()->getDefaultCollator();
        } catch (const DBException& ex) {
            if (!isStaleRouterInfoError(ex)) {
                throw;
            }
            // The unsuccessful ordered timeseries insert will resolve into a sequence of unordered
            // inserts. Therefore, do not set the failed operation status on the operation sharding
            // state here, as it will be set during the unordered insert attempt.
            return ex.toStatus();
        }

        for (auto& batch : batches) {
            auto prepareCommitStatus =
                bucket_catalog::prepareCommit(bucketCatalog, batch, collator);
            if (!prepareCommitStatus.isOK()) {
                return prepareCommitStatus;
            }

            write_ops_utils::makeWriteRequestFromBatch(opCtx, batch, nss, &insertOps, &updateOps);
        }

        hangTimeseriesInsertBeforeWrite.pauseWhileSet();

        auto result =
            internal::performAtomicTimeseriesWrites(opCtx, preConditions, insertOps, updateOps);

        if (!result.isOK()) {
            if (result.code() == ErrorCodes::DuplicateKey) {
                bucket_catalog::resetBucketOIDCounter();
            }
            return result;
        }

        getOpTimeAndElectionId(opCtx, opTime, electionId);

        for (auto& batch : batches) {
            bucket_catalog::finish(bucketCatalog, batch);
            batch.reset();
        }
    } catch (const ExceptionFor<ErrorCodes::TimeseriesBucketCompressionFailed>& ex) {
        bucket_catalog::freeze(
            bucketCatalog,
            bucket_catalog::BucketId{ex->collectionUUID(), ex->bucketId(), ex->keySignature()});
        LOGV2_WARNING(
            8793900,
            "Encountered corrupt bucket while performing insert, will retry on a new bucket",
            "bucketId"_attr = ex->bucketId());
        return ex.toStatus();
    }

    return Status::OK();
}

void populateDocsToRetryFromWriteBatch(
    std::shared_ptr<mongo::timeseries::bucket_catalog::WriteBatch> batch,
    std::vector<size_t>& docsToRetry) {
    for (auto index : batch->userBatchIndices) {
        docsToRetry.emplace_back(index);
    };
}

void populateErrorsFromWriteBatches(OperationContext* opCtx,
                                    bucket_catalog::TimeseriesWriteBatches& batches,
                                    size_t startIndex,
                                    size_t endIndex,
                                    Status errorStatus,
                                    std::vector<mongo::write_ops::WriteError>& errors) {
    invariant(endIndex < batches.size() && startIndex >= 0 && startIndex <= endIndex);
    for (auto batchIndex = startIndex; batchIndex <= endIndex; batchIndex++) {
        auto batch = batches[batchIndex];
        for (auto index : batch->userBatchIndices) {
            populateError(opCtx, static_cast<size_t>(index), errorStatus, &errors);
        }
    }
}

/**
 * Handles the result of attempting to commit a WriteBatch as part of an unordered insert. This
 * function will handle populating the errors vector, vector of documents that need to be retried,
 * and aborting WriteBatches as needed.
 *
 * If a non-continuable error was encountered, populates the errors vector with the indices of all
 * measurements for all batches after, and including, the batch that encountered a non-continuable
 * error. Sets `canContinue` to false in this case.
 */
void processUnorderedCommitResult(OperationContext* opCtx,
                                  commit_result::Result commitResult,
                                  bucket_catalog::TimeseriesWriteBatches& batches,
                                  size_t batchIndex,
                                  std::vector<size_t>& docsToRetry,
                                  std::vector<mongo::write_ops::WriteError>& errors,
                                  boost::optional<repl::OpTime>& opTime,
                                  boost::optional<OID>& electionId,
                                  bool* canContinue) {

    auto& bucketCatalog = bucket_catalog::GlobalBucketCatalog::get(opCtx->getServiceContext());
    auto batch = batches[batchIndex];

    auto finishBatch = [&]() {
        getOpTimeAndElectionId(opCtx, &opTime, &electionId);
        bucket_catalog::finish(bucketCatalog, batch);
    };
    auto addDocsToRetry = [&]() {
        populateDocsToRetryFromWriteBatch(batch, docsToRetry);
    };
    auto abortBatch = [&](Status errorStatus) {
        abort(bucketCatalog, batch, errorStatus);
    };
    auto abandonSnapshot = [&]() {
        shard_role_details::getRecoveryUnit(opCtx)->abandonSnapshot();
    };
    auto populateErrorsForBatch = [&](Status errorStatus) {
        populateErrorsFromWriteBatches(opCtx, batches, batchIndex, batchIndex, errorStatus, errors);
    };
    auto handleNonContinuableError = [&](Status errorStatus) {
        *canContinue = false;
        populateErrorsFromWriteBatches(
            opCtx, batches, batchIndex, batches.size() - 1, errorStatus, errors);
    };

    visit(OverloadedVisitor{
              [&](const commit_result::Success&) { finishBatch(); },
              [&](const commit_result::ContinuableError& result) {
                  populateErrorsForBatch(result.error);
              },
              [&](const commit_result::ContinuableErrorWithAbortBatch& result) {
                  populateErrorsForBatch(result.error);
                  abortBatch(result.error);
              },
              [&](const commit_result::ContinuableRetryableError&) { addDocsToRetry(); },
              [&](const commit_result::ContinuableRetryableErrorWithAbortBatch& result) {
                  addDocsToRetry();
                  abortBatch(result.error);
              },
              [&](const commit_result::ContinuableRetryableErrorWithAbortBatchAbandonSnapshot&
                      result) {
                  addDocsToRetry();
                  abortBatch(result.error);
                  abandonSnapshot();
              },
              [&](const commit_result::NonContinuableErrorWithAbortBatch& result) {
                  handleNonContinuableError(result.error);
                  abortBatch(result.error);
              }},
          commitResult);
};

/**
 * Fills in the stmtIds of each batch in 'writeBatches' from the measurements it staged. Does
 * nothing if the write is not retryable, as stmtIds are only tracked for retryable writes.
 */
void populateStmtIds(OperationContext* opCtx,
                     const mongo::write_ops::InsertCommandRequest& request,
                     bucket_catalog::TimeseriesWriteBatches& writeBatches) {
    if (!isTimeseriesWriteRetryable(opCtx)) {
        return;
    }
    for (auto& writeBatch : writeBatches) {
        writeBatch->stmtIds.reserve(writeBatch->userBatchIndices.size());
        for (auto userBatchIndex : writeBatch->userBatchIndices) {
            writeBatch->stmtIds.push_back(getStmtIdForWriteAt(request, userBatchIndex));
        }
    }
}

/**
 * Stages ordered writes.
 * On success, returns WriteBatches with the staged writes.
 * Returns empty WriteBatches if:
    - Collection acquisition fails, or
    - Retryable writes have been executed, or
    - Staging the measurements encounters an error
 * Sets 'stageStatus' accordingly.
 */
void stageOrderedWritesToBucketCatalog(OperationContext* opCtx,
                                       const mongo::write_ops::InsertCommandRequest& request,
                                       const CollectionPreConditions& preConditions,
                                       std::vector<mongo::write_ops::WriteError>* errors,
                                       StageWritesStatus& stageStatus,
                                       bucket_catalog::TimeseriesWriteBatches& writeBatches) {
    invariant(errors->empty());
    hangInsertIntoBucketCatalogBeforeCheckingTimeseriesCollection.pauseWhileSet();

    stageStatus = StageWritesStatus::kSuccess;

    auto& bucketCatalog = bucket_catalog::GlobalBucketCatalog::get(opCtx->getServiceContext());
    auto& measurementDocs = request.getDocuments();

    // Explicitly hold a reference to the CollectionCatalog, such that the corresponding
    // Collection instances remain valid, and the bucketsColl is not invalidated.
    std::shared_ptr<const CollectionCatalog> catalog;
    const Collection* bucketsColl = nullptr;

    Status collectionAcquisitionStatus = Status::OK();
    TimeseriesOptions timeseriesOptions;

    try {
        // TODO SERVER-122139: This code has a race condition with concurrent collection catalog
        // operations. The returned collection may be an opened collection since it's taken with a
        // MODE_IS locking mode, therefore it ends up becoming a lock-free operation. This can
        // result in a use-after-free error. We temporarily exclude this in order to make evergreen
        // happy, but it should nonetheless be fixed.
        ExcludeTestOnlyCollectionInstantiation exclusion(opCtx);

        // It must be ensured that the CollectionShardingState remains consistent while rebuilding
        // the timeseriesOptions. However, the associated collection must be acquired before
        // we check for the presence of buckets collection. This ensures that a potential
        // ShardVersion mismatch can be detected, before checking for other errors.
        const auto bucketsAcq = acquireAndValidateBucketsCollection(
            opCtx,
            preConditions,
            CollectionAcquisitionRequest::fromOpCtx(
                opCtx, internal::ns(request), AcquisitionPrerequisites::kRead),
            MODE_IS);

        // We want to ensure that the catalog instance after the scope of the acquisition is the
        // same as before the acquisition. Acquiring the collection involves stashing the
        // current catalog instance, so assigning the catalog in scope of the try block ensures
        // that we have a consistent catalog with the acquisition.
        catalog = CollectionCatalog::get(opCtx);

        bucketsColl = bucketsAcq.getCollectionPtr().get();
        // Process timeseriesOptions
        timeseriesOptions = bucketsColl->getTimeseriesOptions().get();
        rebuildOptionsWithGranularityFromConfigServer(opCtx, bucketsAcq.nss(), timeseriesOptions);
    } catch (const DBException& ex) {
        if (!isStaleRouterInfoError(ex)) {
            throw;
        }

        collectionAcquisitionStatus = ex.toStatus();

        auto& oss{OperationShardingState::get(opCtx)};
        oss.setShardingOperationFailedStatus(ex.toStatus());
    }

    if (!collectionAcquisitionStatus.isOK()) {
        populateError(opCtx, /*index=*/0, collectionAcquisitionStatus, errors);
        stageStatus = StageWritesStatus::kCollectionAcquisitionError;
        return;
    }

    // It is a layering violation to have the bucket catalog be privy to the details of writing
    // out buckets with write_ops_exec functions. This callable function is a workaround in the
    // case of an uncompressed bucket that gets reopened. The bucket catalog can blindly call
    // this function handed down from write_ops_exec to write out the bucket as compressed.
    // This can be safely removed when query-based reopening is removed.
    bucket_catalog::CompressAndWriteBucketFunc compressAndWriteBucketFunc =
        compressUncompressedBucketOnReopen;

    auto storageCacheSizeBytes = getStorageCacheSizeBytes(opCtx);

    // Early exit before staging if any statements in the user's batch have been retried. Fallback
    // to unordered one-by-one to handle this.
    if (batchContainsExecutedStatements(opCtx, request, 0, request.getDocuments().size())) {
        stageStatus = StageWritesStatus::kContainsRetry;
        return;
    }

    std::vector<bucket_catalog::WriteStageErrorAndIndex> errorsAndIndices;
    auto stagingStatus =
        bucket_catalog::prepareInsertsToBuckets(opCtx,
                                                bucketCatalog,
                                                bucketsColl,
                                                timeseriesOptions,
                                                opCtx->getOpID(),
                                                bucketsColl->getDefaultCollator(),
                                                storageCacheSizeBytes,
                                                /*earlyReturnOnError=*/true,
                                                compressAndWriteBucketFunc,
                                                measurementDocs,
                                                0,
                                                measurementDocs.size(),
                                                {},
                                                bucket_catalog::AllowQueryBasedReopening::kAllow,
                                                errorsAndIndices,
                                                writeBatches);

    if (!stagingStatus.isOK()) {
        invariant(!errorsAndIndices.empty());
        invariant(writeBatches.empty());
        stageStatus = StageWritesStatus::kStagingError;
        return;
    }

    invariant(errorsAndIndices.empty());
    invariant(!writeBatches.empty());

    populateStmtIds(opCtx, request, writeBatches);
}

struct OrderedTimeseriesWritesAtomicResult {
    Status status{Status::OK()};
    bool doRetry{true};  // Only has meaning on !status.isOK().
};
/**
 * Writes to the underlying system.buckets collection as a series of ordered time-series inserts.
 * Returns status code and whether to retry if the status is not OK. Errors are populated as
 * appropriate on failure as well as containsRetry which is used at a higher layer to report a retry
 * count metric on the top-level user operation.
 */
OrderedTimeseriesWritesAtomicResult performOrderedTimeseriesWritesAtomically(
    OperationContext* opCtx,
    const mongo::write_ops::InsertCommandRequest& request,
    const CollectionPreConditions& preConditions,
    std::vector<mongo::write_ops::WriteError>* errors,
    boost::optional<repl::OpTime>* opTime,
    boost::optional<OID>* electionId,
    bool* containsRetry) {
    auto& bucketCatalog = bucket_catalog::GlobalBucketCatalog::get(opCtx->getServiceContext());

    bucket_catalog::TimeseriesWriteBatches batches;

    try {
        StageWritesStatus stageStatus = StageWritesStatus::kSuccess;
        stageOrderedWritesToBucketCatalog(
            opCtx, request, preConditions, errors, stageStatus, batches);
        invariant(stageStatus == StageWritesStatus::kSuccess || batches.empty());

        switch (stageStatus) {
            case StageWritesStatus::kContainsRetry:
                *containsRetry = true;
                [[fallthrough]];
            case StageWritesStatus::kStagingError:
                // Don't attempt commit, retry both of these cases as unordered.
                return {.status = Status(ErrorCodes::UnknownError,
                                         "Error during time-series write staging"sv),
                        .doRetry = true};
            case StageWritesStatus::kCollectionAcquisitionError:
                // No retry, an error should be populated by the result
                return {.status = !errors->empty()
                            ? errors->front().getStatus()
                            : Status(ErrorCodes::UnknownError, errorAcquiringCollectionReason),
                        .doRetry = false};
            case StageWritesStatus::kSuccess:
                break;
            default:
                MONGO_UNREACHABLE;
        }

        hangTimeseriesInsertBeforeCommit.pauseWhileSet();

        // Any failure in commit needs to be retried.
        auto commitStatus = commitTimeseriesBucketsAtomically(
            opCtx, request, preConditions, batches, opTime, electionId);
        if (!commitStatus.isOK()) {
            bucket_catalog::abortWriteBatches(bucketCatalog, batches, commitStatus);
        }
        return {.status = commitStatus, .doRetry = true};
    } catch (...) {
        bucket_catalog::abortWriteBatches(bucketCatalog, batches, exceptionToStatus());
        throw;
    }
}

/**
 * Writes to the underlying system.buckets collection. Returns the indices, of the batch
 * which were attempted in an update operation, but found no bucket to update. These indices
 * can be passed as the 'indices' parameter in a subsequent call to this function, in order
 * to to be retried.
 * In rare cases due to collision from OID generation, we will also retry inserting those bucket
 * documents for a limited number of times.
 * Returns the indices in the original batch of the measurements that need to be retried in
 * 'docsToRetry'.
 */
std::vector<size_t> performUnorderedTimeseriesWrites(
    OperationContext* opCtx,
    const mongo::write_ops::InsertCommandRequest& request,
    const timeseries::CollectionPreConditions& preConditions,
    size_t start,
    size_t numDocs,
    const bucket_catalog::AllowQueryBasedReopening allowQueryBasedReopening,
    std::vector<size_t>& docsToRetry,
    std::vector<mongo::write_ops::WriteError>* errors,
    boost::optional<repl::OpTime>* opTime,
    boost::optional<OID>* electionId,
    bool* containsRetry,
    absl::flat_hash_map<int, int>& retryAttemptsForDup) {
    bucket_catalog::TimeseriesWriteBatches batches;
    boost::optional<UUID> optUuid = boost::none;
    auto& bucketCatalog = bucket_catalog::GlobalBucketCatalog::get(opCtx->getServiceContext());

    try {
        // We may have already set this value to true, if we are calling into the unordered path as
        // a fallback from the ordered path.
        if (!*containsRetry) {
            *containsRetry = batchContainsExecutedStatements(opCtx, request, start, numDocs);
        }

        if (*containsRetry || !docsToRetry.empty()) {
            stageUnorderedWritesToBucketCatalogUnoptimized(opCtx,
                                                           request,
                                                           preConditions,
                                                           start,
                                                           numDocs,
                                                           allowQueryBasedReopening,
                                                           docsToRetry,
                                                           optUuid,
                                                           errors,
                                                           batches);
        } else {
            stageUnorderedWritesToBucketCatalog(opCtx,
                                                request,
                                                preConditions,
                                                start,
                                                numDocs,
                                                allowQueryBasedReopening,
                                                optUuid,
                                                errors,
                                                batches);
        }

        tassert(9213700,
                "Timeseries insert did not find bucket collection UUID, but staged inserts in "
                "the in-memory bucket catalog.",
                optUuid || batches.empty());

        hangTimeseriesInsertBeforeCommit.pauseWhileSet();

        if (batches.empty()) {
            return {};
        }

        docsToRetry.clear();
        bool canContinue = true;

        UUID collectionUUID = *optUuid;
        for (size_t i = 0; i < batches.size() && canContinue; ++i) {
            auto& batch = batches[i];
            try {
                commit_result::Result result =
                    internal::commitTimeseriesBucketForBatch(opCtx,
                                                             batch,
                                                             request,
                                                             preConditions,
                                                             *errors,
                                                             *opTime,
                                                             *electionId,
                                                             retryAttemptsForDup);

                processUnorderedCommitResult(opCtx,
                                             result,
                                             batches,
                                             /*batchIndex=*/i,
                                             docsToRetry,
                                             *errors,
                                             *opTime,
                                             *electionId,
                                             &canContinue);
            } catch (const ExceptionFor<ErrorCodes::TimeseriesBucketCompressionFailed>& ex) {
                auto bucketId = ex.extraInfo<timeseries::BucketCompressionFailure>()->bucketId();
                auto keySignature =
                    ex.extraInfo<timeseries::BucketCompressionFailure>()->keySignature();

                bucket_catalog::freeze(
                    bucketCatalog,
                    bucket_catalog::BucketId{collectionUUID, bucketId, keySignature});

                LOGV2_WARNING(
                    8607200,
                    "Failed to compress bucket for time-series insert, please retry your write",
                    "bucketId"_attr = bucketId);

                for (auto index : batch->userBatchIndices) {
                    populateError(opCtx, index, ex.toStatus(), errors);
                }
            }

            batch.reset();
        }

        // If we cannot continue the request, we should convert all the 'docsToRetry' into an error.
        if (!canContinue) {
            invariant(!errors->empty());
            auto errorStatus = errors->back().getStatus();
            for (auto&& index : docsToRetry) {
                errors->emplace_back(index, errorStatus);
            }
            docsToRetry.clear();

            // The batches after the one which failed were never committed, and their measurements
            // have already had errors populated for them.
            bucket_catalog::abortWriteBatches(bucketCatalog, batches, errorStatus);
        }
    } catch (...) {
        bucket_catalog::abortWriteBatches(bucketCatalog, batches, exceptionToStatus());
        throw;
    }

    return docsToRetry;
}
}  // namespace

NamespaceString ns(const mongo::write_ops::InsertCommandRequest& request) {
    return request.getNamespace();
}

Status performAtomicTimeseriesWrites(
    OperationContext* opCtx,
    const CollectionPreConditions& preConditions,
    const std::vector<mongo::write_ops::InsertCommandRequest>& insertOps,
    const std::vector<mongo::write_ops::UpdateCommandRequest>& updateOps) try {
    invariant(!shard_role_details::getLocker(opCtx)->inAWriteUnitOfWork());
    invariant(!opCtx->inMultiDocumentTransaction());
    invariant(!insertOps.empty() || !updateOps.empty());
    auto originalNss =
        !insertOps.empty() ? insertOps.front().getNamespace() : updateOps.front().getNamespace();

    DisableDocumentValidationForInternalOp disableDocumentValidation{opCtx};

    write_ops_exec::LastOpFixer lastOpFixer(opCtx);
    lastOpFixer.startingOp(originalNss);

    const auto coll = preConditions.acquireCollectionAndCheck(
        opCtx,
        CollectionAcquisitionRequest::fromOpCtx(
            opCtx, originalNss, AcquisitionPrerequisites::kWrite),
        MODE_IX);

    if (!coll.exists()) {
        write_ops::assertTimeseriesBucketsCollectionNotFound(originalNss);
    }
    auto ns = coll.nss();
    auto curOp = CurOp::get(opCtx);
    curOp->raiseDbProfileLevel(DatabaseProfileSettings::get(opCtx->getServiceContext())
                                   .getDatabaseProfileLevel(ns.dbName()));

    const bool pdibEnabled = index_builds::primary_driven::enabled(
        opCtx, serverGlobalParams.featureCompatibility.acquireFCVSnapshot());

    WriteUnitOfWork::OplogEntryGroupType oplogEntryGroupType = WriteUnitOfWork::noGroup;
    const bool shouldGroup = pdibEnabled ? (insertOps.size() + updateOps.size() > 1)
                                         : (insertOps.size() > 1 && updateOps.empty());
    if (shouldGroup && !repl::ReplicationCoordinator::get(opCtx)->isOplogDisabledFor(opCtx, ns)) {
        oplogEntryGroupType = WriteUnitOfWork::nonAtomicGroup;
    }
    WriteUnitOfWork wuow{opCtx, oplogEntryGroupType};

    std::vector<repl::OpTime> oplogSlots;
    boost::optional<std::vector<repl::OpTime>::iterator> slot;
    if (!updateOps.empty() &&
        // When primary-driven index builds are enabled, we should avoid allocating op times
        // ourselves because the WriteUnitOfWork will do it for us.
        !pdibEnabled) {
        if (!repl::ReplicationCoordinator::get(opCtx)->isOplogDisabledFor(opCtx, ns)) {
            oplogSlots = repl::getNextOpTimes(opCtx, insertOps.size() + updateOps.size());
            slot = oplogSlots.begin();
        }
    }

    auto participant = TransactionParticipant::get(opCtx);
    // Since we are manually updating the "lastWriteOpTime" before committing, we'll also need to
    // manually reset if the storage transaction is aborted.
    if (slot && participant) {
        shard_role_details::getRecoveryUnit(opCtx)->onRollback([](OperationContext* opCtx) {
            TransactionParticipant::get(opCtx).setLastWriteOpTime(opCtx, repl::OpTime());
        });
    }

    std::vector<InsertStatement> inserts;
    inserts.reserve(insertOps.size());

    for (auto& op : insertOps) {
        invariant(op.getDocuments().size() == 1);
        auto doc = op.getDocuments().front();

        // Since this bypasses the usual write path, size validation is needed.
        if (MONGO_unlikely(doc.objsize() > BSONObjMaxUserSize)) {
            LOGV2_WARNING(10856500,
                          "Ordered time-series bucket insert is too large.",
                          "bucketSize"_attr = doc.objsize());
            bucket_catalog::markBucketInsertTooLarge(
                bucket_catalog::GlobalBucketCatalog::get(opCtx->getServiceContext()), coll.uuid());

            return {ErrorCodes::BSONObjectTooLarge,
                    "Ordered time-series bucket insert is too large"};
        }

        inserts.emplace_back(op.getStmtIds() ? *op.getStmtIds()
                                             : std::vector<StmtId>{kUninitializedStmtId},
                             doc,
                             slot ? *(*slot)++ : OplogSlot{});
    }

    if (!insertOps.empty()) {
        auto status = collection_internal::insertDocuments(
            opCtx, coll.getCollectionPtr(), inserts.begin(), inserts.end(), &curOp->debug());
        if (!status.isOK()) {
            return status;
        }
        if (slot && participant) {
            // Manually sets the timestamp so that the "prevOpTime" field in the oplog entry is
            // correctly chained to the previous operations.
            participant.setLastWriteOpTime(opCtx, *(std::prev(*slot)));
        }
    }

    for (auto& op : updateOps) {
        invariant(op.getUpdates().size() == 1);
        auto& update = op.getUpdates().front();

        invariant(coll.getCollectionPtr()->isClustered());
        auto recordId = record_id_helpers::keyForElem(update.getQ()["_id"]);

        auto original = coll.getCollectionPtr()->docFor(opCtx, recordId);

        CollectionUpdateArgs args{original.value()};
        args.criteria = update.getQ();
        if (const auto& stmtIds = op.getStmtIds()) {
            args.stmtIds = *stmtIds;
        }
        args.source = OperationSource::kTimeseriesInsert;

        BSONObj updated;
        BSONObj diffFromUpdate;
        const BSONObj* diffOnIndexes =
            collection_internal::kUpdateAllIndexes;  // Assume all indexes are affected.
        if (update.getU().type() == mongo::write_ops::UpdateModification::Type::kDelta) {
            diffFromUpdate = update.getU().getDiff();
            updated = doc_diff::applyDiff(original.value(),
                                          diffFromUpdate,
                                          update.getU().mustCheckExistenceForInsertOperations(),
                                          update.getU().verifierFunction);
            diffOnIndexes = &diffFromUpdate;
            args.update = update_oplog_entry::makeDeltaOplogEntry(diffFromUpdate);
        } else {
            invariant(false, "Unexpected update type");
        }

        // Since this bypasses the usual write path, size validation is needed.
        if (MONGO_unlikely(updated.objsize() > BSONObjMaxUserSize)) {
            LOGV2_WARNING(
                10856501,
                "Ordered time-series bucket update is too large. Will internally retry write on "
                "a new bucket.",
                "bucketSize"_attr = updated.objsize());
            bucket_catalog::markBucketUpdateTooLarge(
                bucket_catalog::GlobalBucketCatalog::get(opCtx->getServiceContext()), coll.uuid());

            return {ErrorCodes::BSONObjectTooLarge,
                    "Ordered time-series bucket update is too large"};
        }

        if (slot) {
            args.oplogSlots = {**slot};
            fassert(5481600,
                    shard_role_details::getRecoveryUnit(opCtx)->setTimestamp(
                        args.oplogSlots[0].getTimestamp()));
        }

        // Verify that control.min.time has not changed between the original and updated
        // bucket documents. For time-series collections sharded on time, control.min.time
        // is the shard key. Changing it would orphan the bucket.
        if constexpr (kDebugBuild) {
            if (auto tsOptions = coll.getCollectionPtr()->getTimeseriesOptions()) {
                auto timeField = tsOptions->getTimeField();
                auto originalMin = original.value()
                                       .getObjectField(timeseries::kBucketControlFieldName)
                                       .getObjectField(timeseries::kBucketControlMinFieldName);
                auto updatedMin = updated.getObjectField(timeseries::kBucketControlFieldName)
                                      .getObjectField(timeseries::kBucketControlMinFieldName);
                auto originalMinTime = originalMin.getField(timeField);
                auto updatedMinTime = updatedMin.getField(timeField);
                invariant(originalMinTime.binaryEqualValues(updatedMinTime),
                          "control.min.time must not change in a bucket update");
            }
        }

        collection_internal::updateDocument(opCtx,
                                            coll.getCollectionPtr(),
                                            recordId,
                                            original,
                                            updated,
                                            diffOnIndexes,
                                            /*indexesAffected=*/nullptr,
                                            &curOp->debug(),
                                            &args);
        if (slot) {
            if (participant) {
                // Manually sets the timestamp so that the "prevOpTime" field in the oplog entry is
                // correctly chained to the previous operations.
                participant.setLastWriteOpTime(opCtx, **slot);
            }
            ++(*slot);
        }
    }

    if (MONGO_unlikely(failAtomicTimeseriesWrites.shouldFail())) {
        return {ErrorCodes::FailPointEnabled,
                "Failing time-series writes due to failAtomicTimeseriesWrites fail point"};
    }

    wuow.commit();

    lastOpFixer.finishedOpSuccessfully();

    return Status::OK();
} catch (const ExceptionFor<ErrorCodes::TimeseriesBucketCompressionFailed>&) {
    // If we encounter a TimeseriesBucketCompressionFailure, we should throw to
    // a higher level (write_ops_exec::performUpdates) so that we can freeze the corrupt bucket.
    throw;
} catch (const DBException& ex) {
    return ex.toStatus();
}

Status commitMetaSortedTimeseriesBucketsAtomically(
    OperationContext* opCtx,
    const mongo::write_ops::InsertCommandRequest& request,
    const CollectionPreConditions& preConditions,
    std::vector<std::shared_ptr<bucket_catalog::MetaSortedWriteBatch>>& batches,
    boost::optional<repl::OpTime>* opTime,
    boost::optional<OID>* electionId) {
    // TODO: Error handling is future work. Unlike commitTimeseriesBucketsAtomically(), this does
    // not yet handle stale router info, failed writes (aborting prepared batches), or bucket
    // compression failures.
    auto& bucketCatalog = bucket_catalog::GlobalBucketCatalog::get(opCtx->getServiceContext());

    if (batches.empty()) {
        return Status::OK();
    }

    // Prepare the batches in a consistent order.
    std::sort(batches.begin(), batches.end(), [](const auto& left, const auto& right) {
        return left->partitionedId.id < right->partitionedId.id;
    });

    std::vector<mongo::write_ops::InsertCommandRequest> insertOps;
    std::vector<mongo::write_ops::UpdateCommandRequest> updateOps;

    // Explicitly hold a reference to the CollectionCatalog, such that the corresponding
    // Collection instances remain valid, and the collator is not invalidated.
    std::shared_ptr<const CollectionCatalog> catalog;
    NamespaceString nss;
    const CollatorInterface* collator = nullptr;
    {
        // TODO SERVER-122139: This code has a race condition with concurrent collection catalog
        // operations. The returned collection may be an opened collection since it's taken with
        // a MODE_IS locking mode, therefore it ends up becoming a lock-free operation. This can
        // result in a use-after-free error. We temporarily exclude this in order to make
        // testing happy, but it should nonetheless be fixed.
        ExcludeTestOnlyCollectionInstantiation exclusion(opCtx);

        // The associated collection must be acquired before we check for the presence of
        // buckets collection. This ensures that a potential ShardVersion mismatch can be
        // detected, before checking for other errors. Moreover, since e.g.
        // 'prepareMetaSortedCommit()' might block waiting for other batches to complete, limiting
        // the scope of the collectionAcquisition is necessary to prevent deadlocks due to ticket
        // exhaustion.
        const auto bucketsAq = acquireAndValidateBucketsCollection(
            opCtx,
            preConditions,
            CollectionAcquisitionRequest::fromOpCtx(
                opCtx, internal::ns(request), AcquisitionPrerequisites::kRead),
            MODE_IS);

        // We want to ensure that the catalog instance after the scope of the acquisition is the
        // same as before the acquisition. Acquiring the collection involves stashing the
        // current catalog instance, so assigning the catalog in this scope ensures that we have a
        // consistent catalog with the acquisition.
        catalog = CollectionCatalog::get(opCtx);

        nss = bucketsAq.nss();
        collator = bucketsAq.getCollectionPtr()->getDefaultCollator();
    }

    for (auto& batch : batches) {
        bucket_catalog::prepareMetaSortedCommit(bucketCatalog, batch, collator);
        write_ops_utils::makeMetaSortedWriteRequestFromBatch(batch, nss, &insertOps, &updateOps);
    }

    auto result = performAtomicTimeseriesWrites(opCtx, preConditions, insertOps, updateOps);
    if (!result.isOK()) {
        return result;
    }

    getOpTimeAndElectionId(opCtx, opTime, electionId);

    for (auto& batch : batches) {
        bucket_catalog::finishMetaSorted(bucketCatalog, batch);
        batch.reset();
    }

    return Status::OK();
}

commit_result::Result commitTimeseriesBucketForBatch(
    OperationContext* opCtx,
    std::shared_ptr<bucket_catalog::WriteBatch> batch,
    const mongo::write_ops::InsertCommandRequest& request,
    const CollectionPreConditions& preConditions,
    std::vector<mongo::write_ops::WriteError>& errors,
    boost::optional<repl::OpTime>& opTime,
    boost::optional<OID>& electionId,
    absl::flat_hash_map<int, int>& retryAttemptsForDup) try {
    hangCommitTimeseriesBucketBeforeCheckingTimeseriesCollection.pauseWhileSet();

    auto& bucketCatalog = bucket_catalog::GlobalBucketCatalog::get(opCtx->getServiceContext());

    // Explicitly hold a reference to the CollectionCatalog, such that the corresponding
    // Collection instances remain valid, and the collator is not invalidated.
    std::shared_ptr<const CollectionCatalog> catalog;
    const CollatorInterface* collator = nullptr;
    NamespaceString nss;

    try {
        // TODO SERVER-122139: This code has a race condition with concurrent collection catalog
        // operations. The returned collection may be an opened collection since it's taken with a
        // MODE_IS locking mode, therefore it ends up becoming a lock-free operation. This can
        // result in a use-after-free error. We temporarily exclude this in order to make evergreen
        // happy, but it should nonetheless be fixed.
        ExcludeTestOnlyCollectionInstantiation exclusion(opCtx);

        // The associated collection must be acquired before we check for the presence of
        // buckets collection. This ensures that a potential ShardVersion mismatch can be
        // detected, before checking for other errors. Moreover, since e.g. 'prepareCommit()' might
        // block waiting for other batches to complete, limiting the scope of the
        // collectionAcquisition is necessary to prevent deadlocks due to ticket exhaustion.
        const auto bucketsAcq = acquireAndValidateBucketsCollection(
            opCtx,
            preConditions,
            CollectionAcquisitionRequest::fromOpCtx(
                opCtx, internal::ns(request), AcquisitionPrerequisites::kRead),
            MODE_IS);

        // We want to ensure that the catalog instance after the scope of the acquisition is the
        // same as before the acquisition. Acquiring the collection involves stashing the
        // current catalog instance, so assigning the catalog in scope of the try block ensures
        // that we have a consistent catalog with the acquisition.
        catalog = CollectionCatalog::get(opCtx);

        nss = bucketsAcq.nss();
        collator = bucketsAcq.getCollectionPtr()->getDefaultCollator();
    } catch (const DBException& ex) {
        if (!isStaleRouterInfoError(ex)) {
            throw;
        }
        auto& oss{OperationShardingState::get(opCtx)};
        oss.setShardingOperationFailedStatus(ex.toStatus());

        return commit_result::NonContinuableErrorWithAbortBatch{ex.toStatus()};
    }

    auto status = prepareCommit(bucketCatalog, batch, collator);
    if (!status.isOK()) {
        invariant(bucket_catalog::isWriteBatchFinished(*batch));
        return commit_result::ContinuableRetryableError{};
    }

    hangTimeseriesInsertBeforeWrite.pauseWhileSet();

    const auto docId = batch->bucketId.oid;
    const bool performInsert = batch->numPreviouslyCommittedMeasurements == 0;
    if (performInsert) {
        const auto output =
            performTimeseriesInsertFromBatch(opCtx, nss, preConditions, request, batch);
        auto insertStatus = output.result.getStatus();

        if (!insertStatus.isOK()) {
            // Automatically attempts to retry on DuplicateKey error.
            if (insertStatus.code() == ErrorCodes::DuplicateKey &&
                retryAttemptsForDup[batch->userBatchIndices.front()]++ <
                    gTimeseriesInsertMaxRetriesOnDuplicates.load()) {
                return commit_result::ContinuableRetryableErrorWithAbortBatch{insertStatus};
            } else {
                if (insertStatus.code() == ErrorCodes::BSONObjectTooLarge) {
                    LOGV2_WARNING(10856502,
                                  "Unordered time-series bucket insert is too large.",
                                  "statusMsg"_attr = insertStatus.reason());
                    bucket_catalog::markBucketInsertTooLarge(bucketCatalog,
                                                             batch->bucketId.collectionUUID);
                }
                if (output.canContinue)
                    return commit_result::ContinuableErrorWithAbortBatch{insertStatus};
                return commit_result::NonContinuableErrorWithAbortBatch{insertStatus};
            }
        }

        invariant(output.result.getValue().getN() == 1,
                  str::stream() << "Expected 1 insertion of document with _id '" << docId
                                << "', but found " << output.result.getValue().getN() << ".");
    } else {
        auto op = write_ops_utils::makeTimeseriesCompressedDiffUpdateOpFromBatch(opCtx, batch, nss);

        auto const output =
            performTimeseriesUpdate(opCtx, preConditions, batch->bucketKey.metadata, op, request);
        auto updateStatus = output.result.getStatus();

        if ((updateStatus.isOK() && output.result.getValue().getNModified() != 1) ||
            updateStatus.code() == ErrorCodes::WriteConflict ||
            updateStatus.code() == ErrorCodes::TemporarilyUnavailable) {
            return commit_result::ContinuableRetryableErrorWithAbortBatchAbandonSnapshot{
                updateStatus.isOK()
                    ? Status{ErrorCodes::WriteConflict, "Could not update non-existent bucket"}
                    : updateStatus};
        } else if (!updateStatus.isOK()) {
            if (updateStatus.code() == ErrorCodes::BSONObjectTooLarge) {
                LOGV2_WARNING(10856503,
                              "Unordered time-series bucket update is too large.",
                              "statusMsg"_attr = updateStatus.reason());
                bucket_catalog::markBucketUpdateTooLarge(bucketCatalog,
                                                         batch->bucketId.collectionUUID);
            }
            if (output.canContinue) {
                return commit_result::ContinuableErrorWithAbortBatch{updateStatus};
            }
            return commit_result::NonContinuableErrorWithAbortBatch{updateStatus};
        }
    }
    return commit_result::Success{};
} catch (const DBException& ex) {
    auto& bucketCatalog = bucket_catalog::GlobalBucketCatalog::get(opCtx->getServiceContext());
    abort(bucketCatalog, batch, ex.toStatus());
    throw;
}

void performUnorderedTimeseriesWritesWithRetries(
    OperationContext* opCtx,
    const mongo::write_ops::InsertCommandRequest& request,
    const CollectionPreConditions& preConditions,
    size_t start,
    size_t numDocs,
    const bucket_catalog::AllowQueryBasedReopening allowQueryBasedReopening,
    std::vector<mongo::write_ops::WriteError>* errors,
    boost::optional<repl::OpTime>* opTime,
    boost::optional<OID>* electionId,
    bool* containsRetry) {
    std::vector<size_t> docsToRetry;
    absl::flat_hash_map<int, int> retryAttemptsForDup;
    do {
        docsToRetry = performUnorderedTimeseriesWrites(opCtx,
                                                       request,
                                                       preConditions,
                                                       start,
                                                       numDocs,
                                                       allowQueryBasedReopening,
                                                       docsToRetry,
                                                       errors,
                                                       opTime,
                                                       electionId,
                                                       containsRetry,
                                                       retryAttemptsForDup);
        if (!retryAttemptsForDup.empty()) {
            bucket_catalog::resetBucketOIDCounter();
        }
    } while (!docsToRetry.empty());
}


size_t performOrderedTimeseriesWrites(OperationContext* opCtx,
                                      const mongo::write_ops::InsertCommandRequest& request,
                                      const CollectionPreConditions& preConditions,
                                      std::vector<mongo::write_ops::WriteError>* errors,
                                      boost::optional<repl::OpTime>* opTime,
                                      boost::optional<OID>* electionId,
                                      bool* containsRetry) {
    const auto [result, doRetry] = performOrderedTimeseriesWritesAtomically(
        opCtx, request, preConditions, errors, opTime, electionId, containsRetry);

    if (result.isOK()) {
        if (!errors->empty()) {
            invariant(errors->size() == 1);
            return errors->front().getIndex();
        }
        return request.getDocuments().size();
    } else if (doRetry) {
        for (size_t i = 0; i < request.getDocuments().size(); ++i) {
            bucket_catalog::AllowQueryBasedReopening allowQueryBasedReopening =
                result.code() == ErrorCodes::BSONObjectTooLarge
                ? bucket_catalog::AllowQueryBasedReopening::kDisallow
                : bucket_catalog::AllowQueryBasedReopening::kAllow;
            performUnorderedTimeseriesWritesWithRetries(opCtx,
                                                        request,
                                                        preConditions,
                                                        i,
                                                        1,
                                                        allowQueryBasedReopening,
                                                        errors,
                                                        opTime,
                                                        electionId,
                                                        containsRetry);
            if (!errors->empty()) {
                return i;  // Return the index of the document that failed.
            }
        }
        return request.getDocuments().size();
    } else {
        // No documents were written.
        // Occurs when collection acquisition fails during ordered atomic writes.
        return 0;
    }
}

size_t performMetaSortedTimeseriesWrites(OperationContext* opCtx,
                                         const mongo::write_ops::InsertCommandRequest& request,
                                         const CollectionPreConditions& preConditions,
                                         std::vector<mongo::write_ops::WriteError>* errors,
                                         boost::optional<repl::OpTime>* opTime,
                                         boost::optional<OID>* electionId,
                                         bool* containsRetry) {
    invariant(errors->empty());
    hangInsertIntoBucketCatalogBeforeCheckingTimeseriesCollection.pauseWhileSet();

    auto& bucketCatalog = bucket_catalog::GlobalBucketCatalog::get(opCtx->getServiceContext());
    const auto& measurementDocs = request.getDocuments();

    // Explicitly hold a reference to the CollectionCatalog, such that the corresponding
    // Collection instances remain valid, and the bucketsColl is not invalidated.
    std::shared_ptr<const CollectionCatalog> catalog;
    const Collection* bucketsColl = nullptr;
    TimeseriesOptions timeseriesOptions;

    {
        // TODO SERVER-122139: See the same exclusion in stageOrderedWritesToBucketCatalog().
        ExcludeTestOnlyCollectionInstantiation exclusion(opCtx);

        // The collection must be acquired before anything else so that a ShardVersion mismatch is
        // detected first. Stale router errors propagate to the caller for now.
        const auto bucketsAcq = acquireAndValidateBucketsCollection(
            opCtx,
            preConditions,
            CollectionAcquisitionRequest::fromOpCtx(
                opCtx, internal::ns(request), AcquisitionPrerequisites::kRead),
            MODE_IS);

        catalog = CollectionCatalog::get(opCtx);
        bucketsColl = bucketsAcq.getCollectionPtr().get();
        timeseriesOptions = bucketsColl->getTimeseriesOptions().get();
        rebuildOptionsWithGranularityFromConfigServer(opCtx, bucketsAcq.nss(), timeseriesOptions);
    }

    // TODO: Support retryable writes. Executed statements need to be filtered out of the batch,
    // otherwise a retry would insert the same measurements twice.
    uassert(ErrorCodes::NotImplemented,
            "Retryable writes are not yet supported for meta-sorted time-series buckets",
            !isTimeseriesWriteRetryable(opCtx));

    std::vector<bucket_catalog::WriteStageErrorAndIndex> errorsAndIndices;
    auto batchedInsertContexts = bucket_catalog::buildBatchedInsertContexts(bucketCatalog,
                                                                            bucketsColl->uuid(),
                                                                            timeseriesOptions,
                                                                            measurementDocs,
                                                                            0,
                                                                            measurementDocs.size(),
                                                                            {},
                                                                            errorsAndIndices);

    // Nothing has been staged yet, so a malformed measurement fails the whole request. Report each
    // error against its measurement and insert nothing.
    if (!errorsAndIndices.empty()) {
        for (auto& [status, index] : errorsAndIndices) {
            populateError(opCtx, index, status, errors);
        }
        return 0;
    }

    // The reopening-only parameters are ignored by the meta-sorted staging path, see
    // stageMetaSortedWritesToBucketCatalog().
    auto storageCacheSizeBytes = getStorageCacheSizeBytes(opCtx);
    bucket_catalog::TimeseriesWriteBatches batches;
    try {
        for (auto& batchedInsertContext : batchedInsertContexts) {
            bucket_catalog::stageMetaSortedWritesToBucketCatalog(
                opCtx,
                bucketCatalog,
                bucketsColl,
                opCtx->getOpID(),
                bucketsColl->getDefaultCollator(),
                storageCacheSizeBytes,
                compressUncompressedBucketOnReopen,
                bucket_catalog::AllowQueryBasedReopening::kAllow,
                batchedInsertContext,
                batches);
        }

        hangTimeseriesInsertBeforeCommit.pauseWhileSet();

        // The staging path hands back the batches as generic WriteBatches, but they are all
        // MetaSortedWriteBatches.
        std::vector<std::shared_ptr<bucket_catalog::MetaSortedWriteBatch>> metaSortedBatches;
        metaSortedBatches.reserve(batches.size());
        for (auto& batch : batches) {
            metaSortedBatches.push_back(
                std::static_pointer_cast<bucket_catalog::MetaSortedWriteBatch>(batch));
        }

        auto commitStatus = commitMetaSortedTimeseriesBucketsAtomically(
            opCtx, request, preConditions, metaSortedBatches, opTime, electionId);
        if (!commitStatus.isOK()) {
            bucket_catalog::abortWriteBatches(bucketCatalog, batches, commitStatus);
            populateError(opCtx, 0, commitStatus, errors);
            return 0;
        }
    } catch (...) {
        bucket_catalog::abortWriteBatches(bucketCatalog, batches, exceptionToStatus());
        throw;
    }

    return measurementDocs.size();
}

void rewriteIndicesForSubsetOfBatch(OperationContext* opCtx,
                                    const mongo::write_ops::InsertCommandRequest& request,
                                    const std::vector<size_t>& originalIndices,
                                    bucket_catalog::TimeseriesWriteBatches& writeBatches) {
    for (auto& writeBatch : writeBatches) {
        for (auto& index : writeBatch->userBatchIndices) {
            invariant(index < originalIndices.size());
            index = originalIndices[index];
        }
    }
    populateStmtIds(opCtx, request, writeBatches);
}

void processErrorsForSubsetOfBatch(
    OperationContext* opCtx,
    const std::vector<bucket_catalog::WriteStageErrorAndIndex>& errorsAndIndices,
    const std::vector<size_t>& originalIndices,
    std::vector<mongo::write_ops::WriteError>* errors) {
    for (auto& [errorStatus, index] : errorsAndIndices) {
        invariant(index < originalIndices.size());
        populateError(opCtx, originalIndices[index], errorStatus, errors);
    }
}

void stageUnorderedWritesToBucketCatalog(
    OperationContext* opCtx,
    const mongo::write_ops::InsertCommandRequest& request,
    const CollectionPreConditions& preConditions,
    size_t startIndex,
    size_t numDocsToStage,
    const bucket_catalog::AllowQueryBasedReopening allowQueryBasedReopening,
    boost::optional<UUID>& optUuid,
    std::vector<mongo::write_ops::WriteError>* errors,
    bucket_catalog::TimeseriesWriteBatches& writeBatches) {

    hangInsertIntoBucketCatalogBeforeCheckingTimeseriesCollection.pauseWhileSet();

    auto& bucketCatalog = bucket_catalog::GlobalBucketCatalog::get(opCtx->getServiceContext());

    // Explicitly hold a reference to the CollectionCatalog, such that the corresponding
    // Collection instances remain valid, and the bucketsColl is not invalidated.
    std::shared_ptr<const CollectionCatalog> catalog;
    const Collection* bucketsColl = nullptr;
    TimeseriesOptions timeseriesOptions;

    try {
        // TODO SERVER-122139: This code has a race condition with concurrent collection catalog
        // operations. The returned collection may be an opened collection since it's taken with a
        // MODE_IS locking mode, therefore it ends up becoming a lock-free operation. This can
        // result in a use-after-free error. We temporarily exclude this in order to make evergreen
        // happy, but it should nonetheless be fixed.
        ExcludeTestOnlyCollectionInstantiation exclusion(opCtx);

        // It must be ensured that the CollectionShardingState remains consistent while rebuilding
        // the timeseriesOptions. However, the associated collection must be acquired before
        // we check for the presence of buckets collection. This ensures that a potential
        // ShardVersion mismatch can be detected, before checking for other errors.
        const auto bucketsAcq = acquireAndValidateBucketsCollection(
            opCtx,
            preConditions,
            CollectionAcquisitionRequest::fromOpCtx(
                opCtx, internal::ns(request), AcquisitionPrerequisites::kRead),
            MODE_IS);

        // We want to ensure that the catalog instance after the scope of the acquisition is the
        // same as before the acquisition. Acquiring the collection involves stashing the
        // current catalog instance, so assigning the catalog in scope of the try block ensures
        // that we have a consistent catalog with the acquisition.
        catalog = CollectionCatalog::get(opCtx);

        bucketsColl = bucketsAcq.getCollectionPtr().get();
        optUuid = bucketsColl->uuid();
        // Process timeseriesOptions
        timeseriesOptions = bucketsColl->getTimeseriesOptions().get();
        rebuildOptionsWithGranularityFromConfigServer(opCtx, bucketsAcq.nss(), timeseriesOptions);
    } catch (const DBException& ex) {
        if (!isStaleRouterInfoError(ex)) {
            throw;
        }

        auto collectionAcquisitionStatus = ex.toStatus();
        auto& oss{OperationShardingState::get(opCtx)};
        oss.setShardingOperationFailedStatus(collectionAcquisitionStatus);

        // Emplace errors with the collectionAcquisitionStatus for all of the measurements we're
        // inserting, and return an empty vector of WriteBatches.
        auto addCollectionAcquisitionError = [&](size_t index) {
            invariant(index < request.getDocuments().size());
            populateError(opCtx, index, collectionAcquisitionStatus, errors);
        };

        for (size_t i = startIndex; i < startIndex + numDocsToStage; i++) {
            addCollectionAcquisitionError(i);
        }

        return;
    }

    bucket_catalog::CompressAndWriteBucketFunc compressAndWriteBucketFunc =
        compressUncompressedBucketOnReopen;
    auto storageCacheSizeBytes = getStorageCacheSizeBytes(opCtx);

    std::vector<bucket_catalog::WriteStageErrorAndIndex> errorsAndIndices;

    auto status = bucket_catalog::prepareInsertsToBuckets(opCtx,
                                                          bucketCatalog,
                                                          bucketsColl,
                                                          timeseriesOptions,
                                                          opCtx->getOpID(),
                                                          bucketsColl->getDefaultCollator(),
                                                          storageCacheSizeBytes,
                                                          /*earlyReturnOnError=*/false,
                                                          compressAndWriteBucketFunc,
                                                          request.getDocuments(),
                                                          startIndex,
                                                          numDocsToStage,
                                                          /*indices=*/{},
                                                          allowQueryBasedReopening,
                                                          errorsAndIndices,
                                                          writeBatches);

    // Even if we encountered errors, in the unordered path we will continue and stage write
    // batches for any measurements that we can.
    invariant(status);

    for (auto& [errorStatus, index] : errorsAndIndices) {
        populateError(opCtx, index, errorStatus, errors);
    }
    populateStmtIds(opCtx, request, writeBatches);
}

void stageUnorderedWritesToBucketCatalogUnoptimized(
    OperationContext* opCtx,
    const mongo::write_ops::InsertCommandRequest& request,
    const CollectionPreConditions& preConditions,
    size_t startIndex,
    size_t numDocsToStage,
    const bucket_catalog::AllowQueryBasedReopening allowQueryBasedReopening,
    const std::vector<size_t>& docsToRetry,
    boost::optional<UUID>& optUuid,
    std::vector<mongo::write_ops::WriteError>* errors,
    bucket_catalog::TimeseriesWriteBatches& writeBatches) {

    hangInsertIntoBucketCatalogBeforeCheckingTimeseriesCollection.pauseWhileSet();

    auto& bucketCatalog = bucket_catalog::GlobalBucketCatalog::get(opCtx->getServiceContext());

    // Explicitly hold a reference to the CollectionCatalog, such that the corresponding
    // Collection instances remain valid, and the bucketsColl is not invalidated.
    std::shared_ptr<const CollectionCatalog> catalog;
    const Collection* bucketsColl = nullptr;
    TimeseriesOptions timeseriesOptions;

    try {
        // TODO SERVER-122139: This code has a race condition with concurrent collection catalog
        // operations. The returned collection may be an opened collection since it's taken with a
        // MODE_IS locking mode, therefore it ends up becoming a lock-free operation. This can
        // result in a use-after-free error. We temporarily exclude this in order to make evergreen
        // happy, but it should nonetheless be fixed.
        ExcludeTestOnlyCollectionInstantiation exclusion(opCtx);

        // It must be ensured that the CollectionShardingState remains consistent while rebuilding
        // the timeseriesOptions. However, the associated collection must be acquired before
        // we check for the presence of buckets collection. This ensures that a potential
        // ShardVersion mismatch can be detected, before checking for other errors.
        const auto bucketsAcq = acquireAndValidateBucketsCollection(
            opCtx,
            preConditions,
            CollectionAcquisitionRequest::fromOpCtx(
                opCtx, internal::ns(request), AcquisitionPrerequisites::kRead),
            MODE_IS);

        // We want to ensure that the catalog instance after the scope of the acquisition is the
        // same as before the acquisition. Acquiring the collection involves stashing the
        // current catalog instance, so assigning the catalog in scope of the try block ensures
        // that we have a consistent catalog with the acquisition.
        catalog = CollectionCatalog::get(opCtx);

        bucketsColl = bucketsAcq.getCollectionPtr().get();
        optUuid = bucketsColl->uuid();
        // Process timeseriesOptions
        timeseriesOptions = bucketsColl->getTimeseriesOptions().get();
        rebuildOptionsWithGranularityFromConfigServer(opCtx, bucketsAcq.nss(), timeseriesOptions);
    } catch (const DBException& ex) {
        if (!isStaleRouterInfoError(ex)) {
            throw;
        }

        auto collectionAcquisitionStatus = ex.toStatus();
        auto& oss{OperationShardingState::get(opCtx)};
        oss.setShardingOperationFailedStatus(collectionAcquisitionStatus);

        // Emplace errors with the collectionAcquisitionStatus for all of the measurements we're
        // inserting, and return an empty vector of WriteBatches.
        auto addCollectionAcquisitionError = [&](size_t index) {
            invariant(index < request.getDocuments().size());
            populateError(opCtx, index, collectionAcquisitionStatus, errors);
        };

        if (!docsToRetry.empty()) {
            std::for_each(docsToRetry.begin(), docsToRetry.end(), addCollectionAcquisitionError);
        } else {
            for (size_t i = startIndex; i < startIndex + numDocsToStage; i++) {
                addCollectionAcquisitionError(i);
            }
        }
        return;
    }

    std::vector<BSONObj> batchExcludingExecutedStatements;
    std::vector<size_t> originalIndices;
    filterOutExecutedMeasurements(opCtx,
                                  request,
                                  startIndex,
                                  numDocsToStage,
                                  docsToRetry,
                                  batchExcludingExecutedStatements,
                                  originalIndices);
    if (batchExcludingExecutedStatements.empty()) {
        return;
    }

    bucket_catalog::CompressAndWriteBucketFunc compressAndWriteBucketFunc =
        compressUncompressedBucketOnReopen;
    auto storageCacheSizeBytes = getStorageCacheSizeBytes(opCtx);

    std::vector<bucket_catalog::WriteStageErrorAndIndex> errorsAndIndices;

    auto status = bucket_catalog::prepareInsertsToBuckets(
        opCtx,
        bucketCatalog,
        bucketsColl,
        timeseriesOptions,
        opCtx->getOpID(),
        bucketsColl->getDefaultCollator(),
        storageCacheSizeBytes,
        /*earlyReturnOnError=*/false,
        compressAndWriteBucketFunc,
        batchExcludingExecutedStatements,
        /*startIndex=*/0,  // We want to start from the beginning of the filtered batch
        /*numDocsToStage=*/batchExcludingExecutedStatements.size(),
        /*indices=*/{},  // We take indices into account when filtering
        allowQueryBasedReopening,
        errorsAndIndices,
        writeBatches);

    // Even if we encountered errors while staging, in the unordered path we will continue and
    // stage write batches for any measurements that we can.
    invariant(status);

    rewriteIndicesForSubsetOfBatch(opCtx, request, originalIndices, writeBatches);
    processErrorsForSubsetOfBatch(opCtx, errorsAndIndices, originalIndices, errors);
}

}  // namespace mongo::timeseries::write_ops::internal
