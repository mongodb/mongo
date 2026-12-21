// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/commands/fsync.h"

#include "mongo/base/error_codes.h"
#include "mongo/base/status.h"
#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/auth/action_type.h"
#include "mongo/db/auth/authorization_session.h"
#include "mongo/db/auth/resource_pattern.h"
#include "mongo/db/client.h"
#include "mongo/db/commands.h"
#include "mongo/db/commands/fsync_gen.h"
#include "mongo/db/commands/test_commands_enabled.h"
#include "mongo/db/database_name.h"
#include "mongo/db/dbdirectclient.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/rss/replicated_storage_service.h"
#include "mongo/db/shard_role/lock_manager/d_concurrency.h"
#include "mongo/db/shard_role/lock_manager/exception_util.h"
#include "mongo/db/shard_role/lock_manager/lock_manager_defs.h"
#include "mongo/db/shard_role/transaction_resources.h"
#include "mongo/db/storage/backup_cursor_hooks.h"
#include "mongo/db/storage/control/journal_flusher.h"
#include "mongo/db/storage/storage_engine.h"
#include "mongo/logv2/log.h"
#include "mongo/stdx/condition_variable.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/background.h"
#include "mongo/util/duration.h"
#include "mongo/util/str.h"

#include <algorithm>
#include <cstdint>
#include <exception>
#include <string>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kCommand

namespace mongo {
namespace {
/**
 * Maintains a global read lock while mongod is fsyncLocked.
 */
class FSyncLockThread final : public BackgroundJob {
public:
    FSyncLockThread(ServiceContext* serviceContext, bool allowFsyncFailure, Date_t deadline)
        : BackgroundJob(false),
          _serviceContext(serviceContext),
          _allowFsyncFailure(allowFsyncFailure),
          _deadline(deadline) {}

    std::string name() const override {
        return "FSyncLockThread";
    }

    void run() override;

    /**
     * Releases the fsync lock for shutdown.
     */
    void shutdown(std::unique_lock<std::mutex>& lk);

private:
    /**
     * Wait lastApplied to catch lastWritten so we won't write/apply any oplog when fsync locked.
     */
    void _waitUntilLastAppliedCatchupLastWritten();

    /**
     * Check under GlobalRead that lastDurable has caught up to lastWritten. If it's still behind,
     * drop the lock for the journal flush and try again. Returns none on failure.
     */
    boost::optional<Lock::GlobalRead> _catchUpLastDurableAndAcquireGlobalReadLock(
        OperationContext* opCtx);

private:
    ServiceContext* const _serviceContext;
    bool _allowFsyncFailure;
    const Date_t _deadline;
};

// Ensures that only one command is operating on fsyncLock state at a time. As a 'ResourceMutex',
// lock time will be reported for a given user operation.
ResourceMutex fsyncSingleCommandExclusionMutex("fsyncSingleCommandExclusionMutex");

// Protects access to globalFsyncLockThread and other global fsync state.
std::mutex fsyncStateMutex;

// Globally accessible FsyncLockThread to allow shutdown to coordinate with any active fsync cmds.
// Must acquire the 'fsyncStateMutex' before accessing.
std::unique_ptr<FSyncLockThread> globalFsyncLockThread = nullptr;

class FSyncCore {
public:
    static const char* url() {
        return "http://dochub.mongodb.org/core/fsynccommand";
    }

    ~FSyncCore() {
        // The FSyncLockThread is owned by the FSyncCommand and accesses FsyncCommand state. It must
        // be shut down prior to FSyncCommand destruction.
        std::unique_lock<std::mutex> lk(fsyncStateMutex);
        if (_lockCount > 0) {
            _lockCount = 0;
            releaseFsyncLockSyncCV.notify_one();
            globalFsyncLockThread->wait();
            globalFsyncLockThread.reset(nullptr);
        }
    }

    void checkForInProgressCoordinators(OperationContext* opCtx) {
        DBDirectClient client(opCtx);
        const auto numDDLDocuments =
            client.count(NamespaceString::kShardingDDLCoordinatorsNamespace);

        if (numDDLDocuments != 0) {
            LOGV2_WARNING(781541, "Cannot take lock while sharding coordinators are in progress");
            releaseLock();
            uasserted(ErrorCodes::IllegalOperation,
                      "Cannot take lock while sharding coordinators are in progress");
        }
    }

    void runFsyncCommand(OperationContext* opCtx,
                         const FSyncRequest& request,
                         BSONObjBuilder& result) {
        uassert(ErrorCodes::IllegalOperation,
                "fsync: Cannot execute fsync command from contexts that hold a data lock",
                !shard_role_details::getLocker(opCtx)->isLocked());

        const bool lock = request.getLock();
        const bool forBackup = request.getForBackup();
        LOGV2(20461, "CMD fsync", "lock"_attr = lock, "forBackup"_attr = forBackup);

        // fsync + lock is sometimes used to block writes out of the system and does not care if
        // the `BackupCursorService::fsyncLock` call succeeds.
        const bool allowFsyncFailure = getTestCommandsEnabled() && request.getAllowFsyncFailure();

        if (!lock) {
            // Take a global IS lock to ensure the storage engine is not shutdown
            auto* const storageEngine = opCtx->getServiceContext()->getStorageEngine();
            Lock::GlobalLock global(opCtx, MODE_IS);
            storageEngine->flushAllFiles(opCtx, /*callerHoldsReadLock=*/true);

            // This field has had a dummy value since MMAP went away. It is undocumented.
            // Maintaining it so as not to cause unnecessary user pain across upgrades.
            result.append("numFiles", 1);
            return;
        }

        Lock::ExclusiveLock lk(opCtx, fsyncSingleCommandExclusionMutex);

        const auto lockCountAtStart = getLockCount();
        invariant(lockCountAtStart > 0 || !globalFsyncLockThread);

        acquireLock();

        if (lockCountAtStart == 0) {
            Status status = Status::OK();
            {
                std::unique_lock<std::mutex> lk(fsyncStateMutex);
                threadStatus = Status::OK();
                threadStarted = false;
                // The worker has its own opCtx. Bound durability retries even without maxTimeMS.
                const auto timeout = Milliseconds{request.getFsyncLockAcquisitionTimeoutMillis()};
                const auto deadline = std::min(opCtx->getDeadline(), Date_t::now() + timeout);
                globalFsyncLockThread = std::make_unique<FSyncLockThread>(
                    opCtx->getServiceContext(), allowFsyncFailure, deadline);
                globalFsyncLockThread->go();

                while (!threadStarted && threadStatus.isOK()) {
                    acquireFsyncLockSyncCV.wait(lk);
                }

                // 'threadStatus' must be copied while 'fsyncStateMutex' is held.
                status = threadStatus;
            }

            if (!status.isOK()) {
                releaseLock();
                LOGV2_WARNING(20468,
                              "fsyncLock failed. Lock count reset to 0. Status: {error}",
                              "error"_attr = status);
                uassertStatusOK(status);
            }
        }
        if (forBackup) {
            // The check must be performed only if the fsync+lock command has been issued for backup
            // purposes (through monogs). There are valid cases where fsync+lock can be invoked on
            // the mongod while DDLs are in progress.
            checkForInProgressCoordinators(opCtx);
        }

        LOGV2(20462,
              "mongod is locked and no writes are allowed",
              "lockCount"_attr = getLockCount(),
              "seeAlso"_attr = url());
        result.append("info", "now locked against writes, use db.fsyncUnlock() to unlock");
        result.append("lockCount", getLockCount());
        result.append("seeAlso", url());

        return;
    }

    bool runFsyncUnlockCommand(OperationContext* opCtx,
                               const BSONObj& cmdObj,
                               BSONObjBuilder& result);

    /**
     * Returns whether we are currently fsyncLocked. For use by callers not holding fsyncStateMutex.
     */
    bool fsyncLocked() {
        std::unique_lock<std::mutex> lkFsyncLocked(_fsyncLockedMutex);
        return _fsyncLocked;
    }

    /**
     * For callers not already holding 'fsyncStateMutex'.
     */
    int64_t getLockCount() {
        std::unique_lock<std::mutex> lk(fsyncStateMutex);
        return getLockCount_inLock();
    }

    /**
     * 'fsyncStateMutex' must be held when calling.
     */
    int64_t getLockCount_inLock() {
        return _lockCount;
    }

    void releaseLock() {
        std::unique_lock<std::mutex> lk(fsyncStateMutex);
        releaseLock_inLock(lk);
    }

    /**
     * Returns false if the fsync lock was recursively locked. Returns true if the fysnc lock is
     * released.
     */
    bool releaseLock_inLock(std::unique_lock<std::mutex>& lk) {
        invariant(_lockCount >= 1);
        _lockCount--;

        if (_lockCount == 0) {
            {
                std::unique_lock<std::mutex> lkFsyncLocked(_fsyncLockedMutex);
                _fsyncLocked = false;
            }
            releaseFsyncLockSyncCV.notify_one();
            lk.unlock();
            globalFsyncLockThread->wait();
            globalFsyncLockThread.reset(nullptr);
            return true;
        }
        return false;
    }

    // Allows for control of lock state change between the fsyncLock and fsyncUnlock commands and
    // the FSyncLockThread that maintains the global read lock.
    stdx::condition_variable acquireFsyncLockSyncCV;
    stdx::condition_variable releaseFsyncLockSyncCV;

    // 'fsyncStateMutex' must be held to modify or read.
    Status threadStatus = Status::OK();
    // 'fsyncStateMutex' must be held to modify or read.
    bool threadStarted = false;

private:
    void acquireLock() {
        std::unique_lock<std::mutex> lk(fsyncStateMutex);
        _lockCount++;

        if (_lockCount == 1) {
            std::unique_lock<std::mutex> lkFsyncLocked(_fsyncLockedMutex);
            _fsyncLocked = true;
        }
    }

    // The number of lock requests currently held. We will only release the fsyncLock when this
    // number is decremented to 0. May only be accessed while 'fsyncStateMutex' is held.
    int64_t _lockCount = 0;

    std::mutex _fsyncLockedMutex;
    bool _fsyncLocked = false;
} fsyncCore;

class FSyncCommand : public TypedCommand<FSyncCommand> {
public:
    using Request = FSyncRequest;

    /**
     * Intermediate wrapper to interface with ReplyBuilderInterface.
     */
    class Response {
    public:
        explicit Response(BSONObj obj) : _obj(std::move(obj)) {}

        void serialize(BSONObjBuilder* builder) const {
            builder->appendElements(_obj);
        }

    private:
        const BSONObj _obj;
    };

    class Invocation final : public InvocationBase {
    public:
        using InvocationBase::InvocationBase;

        Response typedRun(OperationContext* opCtx) {
            BSONObjBuilder result;
            fsyncCore.runFsyncCommand(opCtx, this->request(), result);
            return Response{result.obj()};
        }

    private:
        bool supportsWriteConcern() const override {
            return false;
        }

        NamespaceString ns() const override {
            return {};
        }

        void doCheckAuthorization(OperationContext* opCtx) const override {
            auto* as = AuthorizationSession::get(opCtx->getClient());
            uassert(
                ErrorCodes::Unauthorized,
                "unauthorized",
                as->isAuthorizedForActionsOnResource(
                    ResourcePattern::forClusterResource(as->getUserTenantId()), ActionType::fsync));
        }
    };

    AllowedOnSecondary secondaryAllowed(ServiceContext*) const override {
        return AllowedOnSecondary::kAlways;
    }

    bool adminOnly() const override {
        return true;
    }

    std::string help() const override {
        return FSyncCore::url();
    }
};
MONGO_REGISTER_COMMAND(FSyncCommand).forShard();

class FSyncUnlockCommand : public BasicCommand {
public:
    FSyncUnlockCommand() : BasicCommand("fsyncUnlock") {}

    bool supportsWriteConcern(const BSONObj& cmd) const override {
        return false;
    }

    AllowedOnSecondary secondaryAllowed(ServiceContext*) const override {
        return AllowedOnSecondary::kAlways;
    }

    bool adminOnly() const override {
        return true;
    }

    Status checkAuthForOperation(OperationContext* opCtx,
                                 const DatabaseName& dbName,
                                 const BSONObj&) const override {
        bool isAuthorized =
            AuthorizationSession::get(opCtx->getClient())
                ->isAuthorizedForActionsOnResource(
                    ResourcePattern::forClusterResource(dbName.tenantId()), ActionType::unlock);

        return isAuthorized ? Status::OK() : Status(ErrorCodes::Unauthorized, "Unauthorized");
    }

    bool run(OperationContext* opCtx,
             const DatabaseName&,
             const BSONObj& cmdObj,
             BSONObjBuilder& result) override {
        return fsyncCore.runFsyncUnlockCommand(opCtx, cmdObj, result);
    }
};
MONGO_REGISTER_COMMAND(FSyncUnlockCommand).forShard();

bool FSyncCore::runFsyncUnlockCommand(OperationContext* opCtx,
                                      const BSONObj& cmdObj,
                                      BSONObjBuilder& result) {
    {
        LOGV2(20465, "command: unlock requested");

        Lock::ExclusiveLock lk(opCtx, fsyncSingleCommandExclusionMutex);

        std::unique_lock<std::mutex> stateLock(fsyncStateMutex);

        auto lockCount = getLockCount_inLock();

        uassert(ErrorCodes::IllegalOperation, "fsyncUnlock called when not locked", lockCount != 0);

        releaseLock_inLock(stateLock);

        // Relies on the lock to be released in 'releaseLock_inLock()' when the release brings
        // the lock count to 0.
        if (stateLock) {
            // If we're still locked then lock count is not zero.
            invariant(lockCount > 0);
            lockCount = getLockCount_inLock();
        } else {
            invariant(getLockCount() == 0);
            lockCount = 0;
        }

        LOGV2(20466, "fsyncUnlock complete", "lockCount"_attr = lockCount);

        result.append("info", str::stream() << "fsyncUnlock completed");
        result.append("lockCount", lockCount);
        return true;
    }
}

void FSyncLockThread::shutdown(std::unique_lock<std::mutex>& stateLock) {
    if (fsyncCore.getLockCount_inLock() > 0) {
        LOGV2_WARNING(20469, "Interrupting fsync because the server is shutting down");
        while (!fsyncCore.releaseLock_inLock(stateLock))
            ;
    }
}

void FSyncLockThread::_waitUntilLastAppliedCatchupLastWritten() {
    auto replCoord = repl::ReplicationCoordinator::get(_serviceContext);
    while (replCoord->getMyLastAppliedOpTimeAndWallTime() !=
           replCoord->getMyLastWrittenOpTimeAndWallTime()) {
        sleepmillis(100);
    }
}

boost::optional<Lock::GlobalRead> FSyncLockThread::_catchUpLastDurableAndAcquireGlobalReadLock(
    OperationContext* opCtx) {
    boost::optional<Lock::GlobalRead> global;
    auto* replCoord = repl::ReplicationCoordinator::get(_serviceContext);

    // Disaggregated storage and arbiters never advance durable this way, so take the lock.
    const auto& provider = rss::ReplicatedStorageService::get(opCtx).getPersistenceProvider();
    if (!provider.supportsFilesystemBackup() || replCoord->getMemberState().arbiter()) {
        global.emplace(opCtx, _deadline, Lock::InterruptBehavior::kThrow);
        return global;
    }

    global.emplace(opCtx, _deadline, Lock::InterruptBehavior::kThrow);
    repl::OpTime durable = replCoord->getMyLastDurableOpTime();
    repl::OpTime written = replCoord->getMyLastWrittenOpTime();
    bool settled = durable >= written;
    bool flushFailed = false;
    while (!settled && Date_t::now() < _deadline) {
        // The journal flusher needs Global IX to update the primary's oplog truncate point.
        global.reset();
        try {
            JournalFlusher::get(opCtx)->waitForJournalFlush(opCtx);
        } catch (const DBException& e) {
            // Timeout and killOp fail acquisition through run()'s handlers below.
            if (e.code() == ErrorCodes::ExceededTimeLimit || ErrorCodes::isInterruption(e.code())) {
                throw;
            }
            if (_allowFsyncFailure) {
                LOGV2_WARNING(13431302,
                              "Locking despite journal flush failure before fsyncLock",
                              "error"_attr = e.toStatus());
                flushFailed = true;
                break;
            }
            LOGV2_ERROR(
                13431301, "Failed to flush journal before fsyncLock", "error"_attr = e.toStatus());
            fsyncCore.threadStatus = e.toStatus();
            fsyncCore.acquireFsyncLockSyncCV.notify_one();
            return boost::none;
        }

        global.emplace(opCtx, _deadline, Lock::InterruptBehavior::kThrow);

        // Read durable first. Both values only move forward.
        durable = replCoord->getMyLastDurableOpTime();
        written = replCoord->getMyLastWrittenOpTime();
        settled = durable >= written;
    }

    if (!settled && !flushFailed) {
        if (_allowFsyncFailure) {
            LOGV2_WARNING(13431303,
                          "Locking with durableOpTime behind writtenOpTime",
                          "durableOpTime"_attr = durable,
                          "writtenOpTime"_attr = written);
        } else {
            LOGV2_ERROR(13431300,
                        "Failed to lock fsync with durableOpTime behind writtenOpTime",
                        "durableOpTime"_attr = durable,
                        "writtenOpTime"_attr = written);
            fsyncCore.threadStatus = Status(ErrorCodes::CommandFailed,
                                            str::stream() << "durableOpTime " << durable.toString()
                                                          << " did not catch up with writtenOpTime "
                                                          << written.toString());
            fsyncCore.acquireFsyncLockSyncCV.notify_one();
            return boost::none;
        }
    }
    if (!global) {
        global.emplace(opCtx, _deadline, Lock::InterruptBehavior::kThrow);
    }
    return global;
}

void FSyncLockThread::run() {
    ThreadClient tc("fsyncLockWorker", _serviceContext->getService());
    // We first lock to stop oplogWriter then wait oplogApplier to apply everything in its buffer.
    // This can make sure we have applied all oplogs that have been written when we fsync lock the
    // server.
    std::lock_guard<std::mutex> writerLk(oplogWriterLockedFsync);
    _waitUntilLastAppliedCatchupLastWritten();
    std::lock_guard<std::mutex> applierLk(oplogApplierLockedFsync);
    std::unique_lock<std::mutex> stateLock(fsyncStateMutex);

    invariant(fsyncCore.getLockCount_inLock() == 1);

    try {
        const ServiceContext::UniqueOperationContext opCtxPtr = cc().makeOperationContext();
        OperationContext& opCtx = *opCtxPtr;

        opCtx.setDeadlineByDate(_deadline, ErrorCodes::ExceededTimeLimit);
        auto global = _catchUpLastDurableAndAcquireGlobalReadLock(&opCtx);
        if (!global) {
            return;
        }

        StorageEngine* storageEngine = _serviceContext->getStorageEngine();

        try {
            storageEngine->flushAllFiles(&opCtx, /*callerHoldsReadLock=*/true);
        } catch (const std::exception& e) {
            if (!_allowFsyncFailure) {
                LOGV2_ERROR(20472, "Error doing flushAll", "error"_attr = e.what());
                fsyncCore.threadStatus = Status(ErrorCodes::CommandFailed, e.what());
                fsyncCore.acquireFsyncLockSyncCV.notify_one();
                return;
            }
        }

        bool backupModeStarted = false;
        auto backupCursorHooks = BackupCursorHooks::get(_serviceContext);
        try {
            const auto& provider =
                rss::ReplicatedStorageService::get(&opCtx).getPersistenceProvider();
            if (provider.supportsFilesystemBackup()) {
                writeConflictRetry(&opCtx,
                                   "beginBackup",
                                   NamespaceString(DatabaseName::kGlobal),
                                   [&opCtx, backupCursorHooks, storageEngine] {
                                       if (backupCursorHooks->enabled()) {
                                           backupCursorHooks->fsyncLock(&opCtx);
                                       } else {
                                           uassertStatusOK(storageEngine->beginBackup());
                                       }
                                   });
                backupModeStarted = true;
            }
        } catch (const DBException& e) {
            if (_allowFsyncFailure) {
                LOGV2_WARNING(20470,
                              "Locking despite storage engine being unable to begin backup",
                              "error"_attr = e);
            } else {
                LOGV2_ERROR(20473, "Storage engine unable to begin backup", "error"_attr = e);
                fsyncCore.threadStatus = e.toStatus();
                fsyncCore.acquireFsyncLockSyncCV.notify_one();
                return;
            }
        }

        fsyncCore.threadStarted = true;
        fsyncCore.acquireFsyncLockSyncCV.notify_one();

        while (fsyncCore.getLockCount_inLock() > 0) {
            LOGV2_WARNING(
                20471,
                "WARNING: instance is locked, blocking all writes. The fsync command has "
                "finished execution, remember to unlock the instance using fsyncUnlock().");
            fsyncCore.releaseFsyncLockSyncCV.wait_for(stateLock, Seconds(60).toSystemDuration());
        }

        if (backupModeStarted) {
            if (backupCursorHooks->enabled()) {
                backupCursorHooks->fsyncUnlock(&opCtx);
            } else {
                storageEngine->endBackup();
            }
        }

    } catch (const ExceptionFor<ErrorCategory::ExceededTimeLimitError>&) {
        LOGV2_ERROR(204739, "Fsync timed out with ExceededTimeLimitError");
        fsyncCore.threadStatus = Status(ErrorCodes::Error::LockTimeout, "Fsync lock timed out");
        fsyncCore.acquireFsyncLockSyncCV.notify_one();
        return;
    } catch (const ExceptionFor<ErrorCodes::LockTimeout>&) {
        LOGV2_ERROR(204740, "Fsync timed out with LockTimeout");
        fsyncCore.threadStatus = Status(ErrorCodes::Error::LockTimeout, "Fsync lock timed out");
        fsyncCore.acquireFsyncLockSyncCV.notify_one();
        return;
    } catch (ExceptionFor<ErrorCategory::Interruption>& ex) {
        LOGV2_ERROR(204741, "Fsync interrupted", "{reason}"_attr = ex.reason());
        fsyncCore.threadStatus = ex.toStatus();
        fsyncCore.acquireFsyncLockSyncCV.notify_one();
        return;
    } catch (const std::exception& e) {
        LOGV2_FATAL(40350, "FSyncLockThread exception", "error"_attr = e.what());
    }
}
}  // namespace

// Exposed publicly via extern in fsync.h.
std::mutex oplogWriterLockedFsync;
std::mutex oplogApplierLockedFsync;

bool lockedForWriting() {
    return fsyncCore.fsyncLocked();
}

void shutdownFsyncLockThread() {
    std::unique_lock stateLock(fsyncStateMutex);
    if (globalFsyncLockThread) {
        globalFsyncLockThread->shutdown(stateLock);
    }
}

}  // namespace mongo
