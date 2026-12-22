// These commands were removed from mongod since the last LTS version, but will still appear in the
// listCommands output of a last LTS version mongod. To increase test coverage and allow us
// to run on same- and mixed-version suites, we allow these commands to have a test defined without
// always existing on the servers being used.
export const commandsRemovedFromMongodSinceLastLTS = [
    "testCommandFeatureFlaggedOnLatestFCV83", // Renamed in 9.1
    "exportCollection", // Removed in 9.1
    "importCollection", // Removed in 9.1
    "voteCommitImportCollection", // Removed in 9.1
    "_flushReshardingStateChange", // Removed in 9.1
];

// These commands were added in mongod since the last LTS version, so will not appear in the
// listCommands output of a last LTS version mongod. We will allow these commands to have a
// test defined without always existing on the mongod being used.
export const commandsAddedToMongodSinceLastLTS = [
    "_flushShardRegistry",
    "_generateSortedIndexKeyRanges",
    "releaseMemory",
    "_shardsvrReshardingDonorGetCloneCount",
    "_shardsvrReshardingDonorFetchFinalCollectionStats",
    "_shardsvrReshardingRecipientFetchFinalCollectionStats",
    "_shardsvrReshardingDonorStartChangeStreamsMonitor",
    "_shardsvrReshardingStepDown",
    "startTrafficRecording",
    "stopTrafficRecording",
    "_shardsvrCheckCanConnectToConfigServer",
    "_shardsvrCloneAuthoritativeMetadata",
    "_shardsvrCommitCreateDatabaseMetadata",
    "_shardsvrCommitDropDatabaseMetadata",
    "_shardsvrDrainOngoingDDLOperations",
    "_shardsvrFetchCollMetadata",
    "_shardsvrRenameIndexMetadata",
    "getTrafficRecordingStatus",
    "_shardsvrReshardDonorInitialize",
    "_shardsvrReshardDonorCriticalSectionStarted",
    "_shardsvrReshardDonorRecipientsFinishedCloning",
    "_shardsvrReshardRecipientInitialize",
    "_shardsvrReshardRecipientClone",
    "_shardsvrReshardRecipientCriticalSectionStarted",
    "_shardsvrReshardCleanupStaleChunks",
    "_shardsvrResolveView",
    "_configsvrStartShardDraining",
    "_shardsvrDropIndexesParticipant",
    "_configsvrShardDrainingStatus",
    "_configsvrStopShardDraining",
    "_shardsvrMergeChunks",
    "_configsvrCommitShardRemoval",
    "testCommandFeatureFlaggedOnLatestFCV91",
    "_shardsvrRecreateRangeDeletionTasks",
    "_shardsvrRecreateRangeDeletionTasksParticipant",
    "_shardsvrUpgradeDowngradeViewlessTimeseries",
    "_shardsvrTimeseriesUpgradeDowngradePrepare",
    "_shardsvrTimeseriesUpgradeDowngradeCommit",
    "persistenceProviderProperties",
    "_shardsvrCommitRefineCollectionShardKey",
    "_shardsvrCommitCollModCollectionMetadata",
    "_shardsvrCommitChunkOperationsMetadata",
    "_shardsvrCommitCreateCollectionMetadata",
    "_shardsvrCommitCreateCollectionChunklessMetadata",
    "_shardsvrCommitDropCollectionMetadata",
    "_shardsvrCommitRenameCollectionMetadata",
    "_shardsvrSplitChunk",
    "_shardsvrSetAllowChunkOperations",
    "_configsvrSetAllowChunkOperations",
    "_configsvrCommitMergeAllPrecomputedChunksOnShard",
    "_configsvrCommitMergeChunks",
    "_configsvrCommitMoveRange",
    "_configsvrCommitSplitChunk",
    "_shardsvrCheckMetadataConsistencySecondaryParticipant",
    "wiredTigerRepair",
    "getMetricsFilteringAllowlist",
    "updateMetricsFilteringAllowlist",
    "clearJoinPlanCache",
    "repairReplicatedMetadata",
    "getSessionTable",
];
