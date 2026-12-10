// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

/**
 * Defines FOR_EACH_RESHARDING_TUNABLE(X), which invokes X(TunableName, serverParameter) for every
 * tunable that mirrors a resharding server parameter. This file intentionally has no include guard:
 * #undef FOR_EACH_RESHARDING_TUNABLE after use.
 *
 * This list is the single source of truth for the mapping between resharding server parameters and
 * tunables. Any new resharding runtime parameter must be added here.
 */
#define FOR_EACH_RESHARDING_TUNABLE(X)                                                             \
    X(AbortUnpreparedTransactionsUponPreparingToBlockWrites,                                       \
      gReshardingAbortUnpreparedTransactionsUponPreparingToBlockWrites)                            \
    X(CollectionClonerBatchSizeCount, gReshardingCollectionClonerBatchSizeCount)                   \
    X(CollectionClonerMaxStalenessSeconds, gReshardingCollectionClonerMaxStalenessSeconds)         \
    X(CollectionClonerWriteThreadCount, gReshardingCollectionClonerWriteThreadCount)               \
    X(CollectionOptionsVerification, gReshardingCollectionOptionsVerification)                     \
    X(CollectionSizeEstimationTimeoutMS, gReshardingCollectionSizeEstimationTimeoutMS)             \
    X(CoordinatorQuiescePeriodMillis, gReshardingCoordinatorQuiescePeriodMillis)                   \
    X(CriticalSectionTimeoutMillis, gReshardingCriticalSectionTimeoutMillis)                       \
    X(DelayBeforeRemainingOperationTimeQueryMillis,                                                \
      gReshardingDelayBeforeRemainingOperationTimeQueryMillis)                                     \
    X(DocumentValidationMaxCollectionSizeBytes,                                                    \
      gReshardingDocumentValidationMaxCollectionSizeBytes)                                         \
    X(DocumentVerification, gReshardingDocumentVerification)                                       \
    X(ExponentialMovingAverageTimeToFetchAndApplyIntervalMillis,                                   \
      gReshardingExponentialMovingAverageTimeToFetchAndApplyIntervalMillis)                        \
    X(ExponentialMovingAverageTimeToFetchAndApplySmoothingFactor,                                  \
      gReshardingExponentialMovingAverageTimeToFetchAndApplySmoothingFactor)                       \
    X(FetchDocumentsToCopyTimeoutSecs, gReshardingFetchDocumentsToCopyTimeoutSecs)                 \
    X(IndexVerification, gReshardingIndexVerification)                                             \
    X(MaxDelayBetweenRemainingOperationTimeQueriesMillis,                                          \
      gReshardingMaxDelayBetweenRemainingOperationTimeQueriesMillis)                               \
    X(MaxReplicationLagSecondsBeforeBuildingIndexes,                                               \
      gReshardingMaxReplicationLagSecondsBeforeBuildingIndexes)                                    \
    X(MinimumOperationDurationMillis, gReshardingMinimumOperationDurationMillis)                   \
    X(OplogApplierMaxLockRequestTimeoutMillis, gReshardingOplogApplierMaxLockRequestTimeoutMillis) \
    X(OplogBatchLimitBytes, gReshardingOplogBatchLimitBytes)                                       \
    X(OplogBatchLimitOperations, gReshardingOplogBatchLimitOperations)                             \
    X(OplogBatchTaskCount, gReshardingOplogBatchTaskCount)                                         \
    X(OplogFetcherInsertBatchLimitBytes, gReshardingOplogFetcherInsertBatchLimitBytes)             \
    X(OplogFetcherInsertBatchLimitOperations, gReshardingOplogFetcherInsertBatchLimitOperations)   \
    X(OplogFetcherSleepMillisBeforeCriticalSection,                                                \
      gReshardingOplogFetcherSleepMillisBeforeCriticalSection)                                     \
    X(OplogFetcherSleepMillisDuringCriticalSection,                                                \
      gReshardingOplogFetcherSleepMillisDuringCriticalSection)                                     \
    X(OplogFetcherTargetPrimaryDuringCriticalSection,                                              \
      gReshardingOplogFetcherTargetPrimaryDuringCriticalSection)                                   \
    X(PerformPrePostConditionValidations, gReshardingPerformPrePostConditionValidations)           \
    X(RemainingReshardingOperationTimePrepareThresholdMillis,                                      \
      gRemainingReshardingOperationTimePrepareThresholdMillis)                                     \
    X(RemainingReshardingOperationTimeThresholdMillis,                                             \
      gRemainingReshardingOperationTimeThresholdMillis)                                            \
    X(RemainingTimeEstimateAccountsForDonorReplicationLag,                                         \
      gReshardingRemainingTimeEstimateAccountsForDonorReplicationLag)                              \
    X(RemainingTimeEstimateAccountsForRecipientReplicationLag,                                     \
      gReshardingRemainingTimeEstimateAccountsForRecipientReplicationLag)                          \
    X(RemainingTimeEstimateBasedOnMovingAverage,                                                   \
      gReshardingRemainingTimeEstimateBasedOnMovingAverage)                                        \
    X(RequireExplicitCommit, gReshardingRequireExplicitCommit)                                     \
    X(TxnClonerProgressBatchSize, gReshardingTxnClonerProgressBatchSize)                           \
    X(VerificationChangeStreamsEventsBatchSizeLimit,                                               \
      gReshardingVerificationChangeStreamsEventsBatchSizeLimit)                                    \
    X(VerificationChangeStreamsEventsBatchTimeLimitMillis,                                         \
      gReshardingVerificationChangeStreamsEventsBatchTimeLimitMillis)                              \
    X(VerificationChangeStreamsGetMoreMaxTimeMS,                                                   \
      gReshardingVerificationChangeStreamsGetMoreMaxTimeMS)                                        \
    X(VerificationChangeStreamsSleepMS, gReshardingVerificationChangeStreamsSleepMS)               \
    X(VerificationDeltaWaitRemainingCriticalSectionPercent,                                        \
      gReshardingVerificationDeltaWaitRemainingCriticalSectionPercent)                             \
    X(WaitForReplicationIntervalMilliseconds, gReshardingWaitForReplicationIntervalMilliseconds)   \
    X(WaitForReplicationTimeoutSeconds, gReshardingWaitForReplicationTimeoutSeconds)
