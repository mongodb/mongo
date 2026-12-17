// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/storage/record_store.h"
#include "mongo/db/storage/spill_table.h"
#include "mongo/db/storage/storage_engine.h"
#include "mongo/util/modules.h"

#include <mutex>
#include <string_view>

namespace mongo {

/**
 * Mock storage engine.
 */
class [[MONGO_MOD_OPEN]] StorageEngineMock : public StorageEngine {
public:
    std::unique_ptr<RecoveryUnit> newRecoveryUnit() final {
        return nullptr;
    }
    bool supportsCappedCollections() const final {
        return true;
    }
    bool supportsCheckpoints() const final {
        return false;
    }
    bool isEphemeral() const override {
        return true;
    }
    void loadMDBCatalog(OperationContext* opCtx, LastShutdownState lastShutdownState) final {}
    void closeMDBCatalog(OperationContext* opCtx) final {}
    bool isMDBCatalogOpen() const final {
        return true;
    }
    void flushAllFiles(OperationContext* opCtx, bool callerHoldsReadLock) override {}
    Status beginBackup() final {
        return Status(ErrorCodes::CommandNotSupported,
                      "The current storage engine doesn't support backup mode");
    }
    void endBackup() final {}
    Status disableIncrementalBackup() override {
        return Status(ErrorCodes::CommandNotSupported,
                      "The current storage engine doesn't support backup mode");
    }
    Timestamp getBackupCheckpointTimestamp() override {
        return Timestamp(0, 0);
    }
    BSONObj getStatus(OperationContext* opCtx) const override {
        return {};
    }
    StatusWith<std::unique_ptr<StorageEngine::StreamingCursor>> beginNonBlockingBackup(
        const StorageEngine::BackupOptions& options) final {
        return Status(ErrorCodes::CommandNotSupported,
                      "The current storage engine doesn't support backup mode");
    }
    void endNonBlockingBackup() final {}
    StatusWith<std::deque<std::string>> extendBackupCursor() final {
        return Status(ErrorCodes::CommandNotSupported,
                      "The current storage engine doesn't support backup mode");
    }
    Status repairRecordStore(OperationContext* opCtx,
                             RecordId catalogId,
                             const NamespaceString& ns) final {
        return Status::OK();
    }
    std::unique_ptr<SpillTable> makeSpillTable(OperationContext* opCtx,
                                               KeyFormat keyFormat,
                                               int64_t thresholdBytes) final {

        return {};
    }

    void dropSpillTable(RecoveryUnit& ru, std::string_view ident) override {
        _droppedSpillIdents.emplace_back(ident);
    };

    const std::vector<std::string>& getDroppedSpillIdents() const {
        return _droppedSpillIdents;
    }

    std::unique_ptr<RecordStore> makeInternalRecordStore(OperationContext* opCtx,
                                                         std::string_view ident,
                                                         KeyFormat keyFormat) final {
        return {};
    }

    void cleanShutdown(ServiceContext* svcCtx, bool memLeakAllowed) final {}
    SnapshotManager* getSnapshotManager() const final {
        return nullptr;
    }
    void setJournalListener(JournalListener* jl) final {}
    bool supportsRecoverToStableTimestamp() const final {
        return false;
    }
    bool supportsRecoveryTimestamp() const final {
        return false;
    }
    bool supportsReadConcernSnapshot() const final {
        return false;
    }
    Status immediatelyCompletePendingDrop(OperationContext* opCtx, std::string_view ident) final {
        return Status::OK();
    }
    StatusWith<Timestamp> recoverToStableTimestamp(OperationContext* opCtx) final {
        fassertFailed(40547);
    }
    boost::optional<Timestamp> getRecoveryTimestamp() const final {
        MONGO_UNREACHABLE;
    }
    boost::optional<Timestamp> getLastStableRecoveryTimestamp() const override {
        MONGO_UNREACHABLE;
    }

    void setLastMaterializedLsn(uint64_t lsn) final {
        if (lsn <= _lastSetMaterializedLsn) {
            return;
        }
        _lastSetMaterializedLsn = lsn;
        _operations.push_back("setLastMaterializedLsn");
    }

    Status setRecoveryCheckpointMetadata(std::string_view checkpointMetadata,
                                         uint64_t checkpointLsn) final {
        _operations.push_back("setRecoveryCheckpointMetadata");
        _lastRecoveryCheckpointLsn = checkpointLsn;
        auto status = _nextRecoveryCheckpointMetadataStatus;
        _nextRecoveryCheckpointMetadataStatus = Status::OK();
        return status;
    }

    void failNextSetRecoveryCheckpointMetadata(Status status) {
        _nextRecoveryCheckpointMetadataStatus = std::move(status);
    }

    void promoteToLeader() final {
        _operations.push_back("promoteToLeader");
    }

    void demoteToFollower() final {}

    void setStableTimestamp(Timestamp stableTimestamp, bool force = false) override {
        _stableTimestamp = stableTimestamp;
    }
    Timestamp getStableTimestamp() const override {
        return _stableTimestamp;
    }
    void setInitialDataTimestamp(Timestamp timestamp) final {}
    Timestamp getInitialDataTimestamp() const override {
        return Timestamp();
    }
    void setOldestTimestamp(Timestamp timestamp, bool force) final {
        _lastSetOldestTimestamp = timestamp;
        _lastSetOldestTimestampForce = force;
        _operations.push_back("setOldestTimestamp");
    }
    Timestamp getOldestTimestamp() const final {
        return {};
    };
    void setStepDownTimestamp(WithLock, Timestamp stepDownTimestamp) override {
        _stepDownTimestamp = stepDownTimestamp;
        ++_setStepDownTimestampCount;
    }
    std::unique_lock<std::mutex> lockStepDown() override {
        return std::unique_lock(_stepdownMutex);
    }
    Timestamp getStepDownTimestamp() const override {
        return _stepDownTimestamp;
    }
    void setOldestActiveTransactionTimestampCallback(
        OldestActiveTransactionTimestampCallback callback) final {}

    Timestamp getAllDurableTimestamp() const final {
        return _allDurableTimestamp;
    }
    boost::optional<Timestamp> getOplogNeededForCrashRecovery() const final {
        return boost::none;
    }
    Timestamp getPinnedOplog() const final {
        return Timestamp();
    }
    std::string getFilesystemPathForDb(const DatabaseName& dbName) const final {
        return "";
    }
    size_t getNumDropPendingIdents() const final {
        return 0;
    }
    void dropIdent(RecoveryUnit& ru, std::string_view ident) final {}
    void dropIdentTimestamped(OperationContext* opCtx,
                              std::string_view ident,
                              Timestamp timestamp) final {}
    void addDropPendingIdent(const DropTime& dropTime, std::shared_ptr<Ident> ident) final {}
    void dropUnknownIdent(RecoveryUnit& ru,
                          const Timestamp& stableTimestamp,
                          std::string_view ident) final {}
    std::shared_ptr<Ident> markIdentInUse(std::string_view ident) final {
        return nullptr;
    }
    TimestampMonitor* getTimestampMonitor() const final {
        return nullptr;
    }
    void startTimestampMonitor(
        std::initializer_list<TimestampMonitor::TimestampListener*> listeners) final {}
    void stopTimestampMonitor() final {}
    void restartTimestampMonitor() final {}

    void checkpoint() final {
        ++_checkpointCount;
    }

    StorageEngine::CheckpointIteration getCheckpointIteration() const final {
        return StorageEngine::CheckpointIteration{0};
    }

    bool hasDataBeenCheckpointed(
        StorageEngine::CheckpointIteration checkpointIteration) const override {
        return false;
    }

    std::string generateNewCollectionIdent(
        const DatabaseName& dbName,
        const boost::optional<std::string_view>& optIdentUniqueTag = boost::none) const final {
        return "";
    }
    std::string generateNewIndexIdent(
        const DatabaseName& dbName,
        const boost::optional<std::string_view>& optIdentUniqueTag = boost::none) const final {
        return "";
    }
    std::string_view getCollectionIdentUniqueTag(std::string_view ident,
                                                 const DatabaseName& dbName) const final {
        return "";
    };
    std::string_view getIndexIdentUniqueTag(std::string_view ident,
                                            const DatabaseName& dbName) const final {
        return "";
    }
    bool storesFilesInDbPath() const final {
        return false;
    }
    int64_t getIdentSize(RecoveryUnit& ru, std::string_view ident) const final {
        return 0;
    }
    KVEngine* getEngine() final {
        return nullptr;
    }
    const KVEngine* getEngine() const final {
        return nullptr;
    }
    KVEngine* getSpillEngine() override {
        return nullptr;
    }
    const KVEngine* getSpillEngine() const override {
        return nullptr;
    }
    MDBCatalog* getMDBCatalog() final {
        return nullptr;
    }
    const MDBCatalog* getMDBCatalog() const final {
        return nullptr;
    }

    StatusWith<Timestamp> pinOldestTimestamp(RecoveryUnit&,
                                             const std::string& requestingServiceName,
                                             Timestamp requestedTimestamp,
                                             bool roundUpIfTooOld) final {
        return Status::OK();
    }

    void unpinOldestTimestamp(const std::string& requestingServiceName) final {}

    void setPinnedOplogTimestamp(const Timestamp& pinnedTimestamp) final {}

    Status oplogDiskLocRegister(OperationContext* opCtx,
                                RecordStore* oplogRecordStore,
                                const Timestamp& opTime,
                                bool orderedCommit) final {
        return Status::OK();
    }

    void waitForAllEarlierOplogWritesToBeVisible(OperationContext* opCtx,
                                                 RecordStore* oplogRecordStore) const override {}

    bool waitUntilDurable(OperationContext* opCtx) override {
        return true;
    }

    bool waitUntilUnjournaledWritesDurable(OperationContext* opCtx,
                                           bool stableCheckpoint) override {
        return true;
    }

    BSONObj setFlagToStorageOptions(const BSONObj& storageEngineOptions,
                                    std::string_view flagName,
                                    boost::optional<bool> flagValue) const final {
        return storageEngineOptions;
    }

    boost::optional<bool> getFlagFromStorageOptions(const BSONObj& storageEngineOptions,
                                                    std::string_view flagName) const final {
        return boost::none;
    }

    [[nodiscard]] BSONObj setStorageTierToStorageOptions(
        const BSONObj& storageEngineOptions, StorageTierLevelEnum value) const override {
        return storageEngineOptions;
    }

    boost::optional<StorageTierLevelEnum> getStorageTierFromStorageOptions(
        const BSONObj& storageEngineOptions) const override {
        return boost::none;
    }

    BSONObj getSanitizedStorageOptionsForSecondaryReplication(const BSONObj& options) const final {
        return options;
    }

    void dump() const final {}

    Status autoCompact(RecoveryUnit&, const AutoCompactOptions& options) final {
        return Status::OK();
    }

    bool hasOngoingLiveRestore() final {
        return false;
    }

    bool isInLeaderMode() final {
        return _isInLeaderMode;
    }

    void setIsInLeaderMode(bool isLeader) {
        _isInLeaderMode = isLeader;
    }

    uint64_t getLastSetMaterializedLsn() const {
        return _lastSetMaterializedLsn;
    }

    uint64_t getLastRecoveryCheckpointLsn() const {
        return _lastRecoveryCheckpointLsn;
    }

    Timestamp getLastSetOldestTimestamp() const {
        return _lastSetOldestTimestamp;
    }

    bool getLastSetOldestTimestampForce() const {
        return _lastSetOldestTimestampForce;
    }

    const std::vector<std::string>& getOperations() const {
        return _operations;
    }

    int getSetStepDownTimestampCount() const {
        return _setStepDownTimestampCount;
    }

    void setAllDurableTimestamp(Timestamp allDurableTimestamp) {
        _allDurableTimestamp = allDurableTimestamp;
    }

    int getCheckpointCount() const {
        return _checkpointCount;
    }

private:
    bool _isInLeaderMode = false;
    uint64_t _lastSetMaterializedLsn = 0;
    uint64_t _lastRecoveryCheckpointLsn = 0;
    std::vector<std::string> _droppedSpillIdents;
    Timestamp _lastSetOldestTimestamp;
    bool _lastSetOldestTimestampForce = false;
    Timestamp _stableTimestamp;
    Timestamp _stepDownTimestamp;
    std::mutex _stepdownMutex;
    Timestamp _allDurableTimestamp;
    int _setStepDownTimestampCount = 0;
    int _checkpointCount = 0;
    std::vector<std::string> _operations;
    Status _nextRecoveryCheckpointMetadataStatus = Status::OK();
};

}  // namespace mongo
