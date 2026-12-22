// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/storage/kv/kv_drop_pending_ident_reaper.h"

#include "mongo/base/error_codes.h"
#include "mongo/bson/timestamp.h"
#include "mongo/db/op_observer/op_observer.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/rss/replicated_storage_service.h"
#include "mongo/db/shard_role/transaction_resources.h"
#include "mongo/db/storage/ident.h"
#include "mongo/db/storage/storage_options.h"
#include "mongo/db/storage/write_unit_of_work.h"
#include "mongo/logv2/log.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/debug_util.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/log_and_backoff.h"
#include "mongo/util/stacktrace.h"

#include <string_view>
#include <utility>
#include <variant>

#include <absl/container/node_hash_map.h>
#include <absl/meta/type_traits.h>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kStorage

namespace mongo {

MONGO_FAIL_POINT_DEFINE(skipCompletingReplicatedPrimaryIdentDrop);

namespace {
boost::optional<Timestamp> getTimestamp(const StorageEngine::DropTime& dropTime) {
    return visit(
        OverloadedVisitor{
            [&](StorageEngine::OldestTimestamp dropTs) { return boost::make_optional(dropTs.t); },
            [&](StorageEngine::StableTimestamp dropTs) { return boost::make_optional(dropTs.t); },
            [](auto) { return boost::optional<Timestamp>(); },
        },
        dropTime);
}
}  // namespace

template <typename Field>
bool KVDropPendingIdentReaper::CompareByDropTime<Field>::operator()(const IdentInfo* a,
                                                                    const IdentInfo* b) const {
    return std::tie(get<Field>(a->dropTime), a->identName) <
        std::tie(get<Field>(b->dropTime), b->identName);
}

template <typename Field>
bool KVDropPendingIdentReaper::CompareByDropTime<Field>::operator()(
    const IdentInfo* a, const StorageEngine::DropTime& b) const {
    return std::get<Field>(a->dropTime) < std::get<Field>(b);
}

template <typename Field>
bool KVDropPendingIdentReaper::CompareByDropTime<Field>::operator()(
    const StorageEngine::DropTime& a, const IdentInfo* b) const {
    return std::get<Field>(a) < std::get<Field>(b->dropTime);
}

bool KVDropPendingIdentReaper::IdentInfo::isExpired(const KVEngine* engine, Timestamp ts) const {
    return !dropInProgress && dropToken.expired() &&
        visit(OverloadedVisitor{
                  [&](auto dropTs) { return dropTs.t < ts; },
                  [](StorageEngine::Immediate) { return true; },
                  [&](StorageEngine::CheckpointIteration iteration) {
                      return engine->hasDataBeenCheckpointed(iteration);
                  },
              },
              dropTime);
}

KVDropPendingIdentReaper::KVDropPendingIdentReaper(KVEngine* engine) : _engine(engine) {}

void KVDropPendingIdentReaper::addDropPendingIdent(const StorageEngine::DropTime& dropTime,
                                                   std::shared_ptr<Ident> ident) {
    std::lock_guard lock(_mutex);

    // Debug instrumentation, BF-42904 was caused by duplicate drops of the same ident, in
    // jstestfuzz tests.  These couldn't be reproduced reliably, and the logs do not capture the
    // context of the first enqueued drop.  This check is intended to catch the first enqueue.
    // TODO: Remove this once duplicate drop issue is resolved.
    const auto& identName = ident->getIdent();
    const bool alreadyPresent = _dropPendingIdents.contains(identName);
    if constexpr (kDebugBuild) {
        if (identName.find("internal-constraintViolations-") != std::string::npos) {
            LOGV2_DEBUG(12644000,
                        1,
                        "Drop-pending ident enqueue",
                        "ident"_attr = identName,
                        "alreadyPresent"_attr = alreadyPresent);
            // This is relatively expensive but only runs for this narrow class of idents, and only
            // in debug builds to catch the issues in jstestfuzz.
            printStackTrace();
        }
    }

    invariant(!alreadyPresent, identName);

    auto& info = _dropPendingIdents[identName];
    info.identName = identName;
    info.dropToken = ident;
    info.dropTime = dropTime;
    _insertIntoDropSet(lock, info);
}

void KVDropPendingIdentReaper::_insertIntoDropSet(WithLock, IdentInfo& info) {
    if (auto ts = getTimestamp(info.dropTime)) {
        invariant(!ts->isNull(), info.identName);
    }

    std::visit(
        OverloadedVisitor{
            [&](StorageEngine::Immediate) { _untimestampedDrops.push_back(&info); },
            [&](StorageEngine::OldestTimestamp ts) { _oldestTimestampDrops.insert(&info); },
            [&](StorageEngine::StableTimestamp ts) { _stableTimestampDrops.insert(&info); },
            [&](StorageEngine::CheckpointIteration iter) { _untimestampedDrops.push_back(&info); },
        },
        info.dropTime);
}

void KVDropPendingIdentReaper::dropUnknownIdent(const StorageEngine::DropTime& dropTime,
                                                std::string_view ident) {
    std::lock_guard lock(_mutex);

    // There may already be drop-pending idents when we reload the catalog and drop all idents not
    // present in the new catalog. If the existing drop is untimestamped or has a drop timestamp
    // before the new one we should keep the existing timestamp. If it's after the new drop
    // timestamp, that means the ident must also have *created* after that timestamp, as that's the
    // only way for an ident which has not yet been dropped at a timestamp to not exist at that
    // timestamp. This means that we've rolled back the creation of the ident, and should convert
    // the drop to an immediate drop.
    if (auto it = _dropPendingIdents.find(ident); it != _dropPendingIdents.end()) {
        auto& info = it->second;
        auto oldTs = getTimestamp(info.dropTime);
        auto newTs = getTimestamp(dropTime);
        if (!oldTs || (newTs && *oldTs <= *newTs)) {
            return;
        }

        std::visit(OverloadedVisitor{
                       [&](StorageEngine::OldestTimestamp) { _oldestTimestampDrops.erase(&info); },
                       [&](StorageEngine::StableTimestamp) { _stableTimestampDrops.erase(&info); },
                       [](auto) { MONGO_UNREACHABLE; },
                   },
                   info.dropTime);

        info.dropTime = StorageEngine::Immediate{};
        _untimestampedDrops.push_back(&info);
        return;
    }

    auto& info = _dropPendingIdents[ident];
    info.identName = std::string(ident);
    info.dropTime = dropTime;
    info.dropTimeIsExact = false;
    _insertIntoDropSet(lock, info);
}

std::shared_ptr<Ident> KVDropPendingIdentReaper::markIdentInUse(std::string_view ident) {
    std::lock_guard<std::mutex> lock(_mutex);
    auto it = _dropPendingIdents.find(ident);
    if (it == _dropPendingIdents.end()) {
        return nullptr;
    }

    auto& info = it->second;

    if (info.dropInProgress) {
        // The ident is being dropped and it's too late to mark the ident as in use.
        return nullptr;
    }

    if (auto existingIdent = info.dropToken.lock()) {
        // This function can be called concurrently and we need to share the same ident at any
        // given time to prevent the reaper from removing idents prematurely.
        return existingIdent;
    }

    auto newIdent = std::make_shared<Ident>(info.identName);
    info.dropToken = newIdent;
    return newIdent;
}

boost::optional<Timestamp> KVDropPendingIdentReaper::getEarliestDropTimestamp() const {
    std::lock_guard<std::mutex> lock(_mutex);
    boost::optional<Timestamp> earliestDropTs;
    if (!_oldestTimestampDrops.empty()) {
        earliestDropTs =
            std::get<StorageEngine::OldestTimestamp>((*_oldestTimestampDrops.cbegin())->dropTime).t;
    }
    if (!_stableTimestampDrops.empty()) {
        auto stableTs =
            std::get<StorageEngine::StableTimestamp>((*_stableTimestampDrops.cbegin())->dropTime).t;
        if (!earliestDropTs || stableTs < *earliestDropTs) {
            earliestDropTs = stableTs;
        }
    }
    return earliestDropTs;
}

std::set<std::string> KVDropPendingIdentReaper::getAllIdentNames() const {
    std::lock_guard<std::mutex> lock(_mutex);
    std::set<std::string> identNames;
    for (const auto& [identName, _] : _dropPendingIdents) {
        identNames.insert(identName);
    }
    return identNames;
}

size_t KVDropPendingIdentReaper::getNumIdents() const {
    std::lock_guard<std::mutex> lock(_mutex);
    return _dropPendingIdents.size();
};

void KVDropPendingIdentReaper::dropIdentsOlderThan(
    OperationContext* opCtx, const StorageEngine::TimestampMonitor::Timestamps& timestamps) {
    {
        std::lock_guard lock(_mutex);
        if (_dropPendingIdents.empty()) {
            LOGV2_DEBUG(13442900, 1, "No drop-pending idents are registered");
            return;
        }
    }

    const bool usesSchemaEpochs =
        rss::ReplicatedStorageService::get(opCtx).getPersistenceProvider().usesSchemaEpochs();

    auto oldestTs = timestamps.oldest;
    auto stableTs = timestamps.stable;

    // On ASC, we need a checkpoint at or after the drop timestamp to ensure that rollback to stable
    // will not attempt to roll back to a point before we dropped the table. However, if we've never
    // taken a checkpoint then we have nothing to roll back to at all and this doesn't apply.
    // On DSC, we need a table to not have any uncheckpointed writes to avoid a race where we try to
    // checkpoint the final writes concurrently with dropping the table and can't because the data
    // is gone. Requiring a checkpoint at or after the drop timestamp is more conservative than
    // needed for this, but there isn't any obvious upside to making it more precise.
    if (!timestamps.checkpoint.isNull()) {
        oldestTs = std::min(oldestTs, timestamps.checkpoint);
        stableTs = std::min(stableTs, timestamps.checkpoint);
    }

    boost::optional<rss::consensus::IntentGuard> writeIntentGuard;
    boost::optional<Lock::GlobalLock> globalLock;
    if (usesSchemaEpochs && !storageGlobalParams.magicRestore) {
        // Replicated drop mode: only primary can proceed. During magic restore, even though
        // we're technically a primary, we're operating in a standby-like mode in that we're
        // not supposed to perform any writes. So we avoid taking the Intent::Write here.
        try {
            writeIntentGuard.emplace(rss::consensus::IntentRegistry::Intent::Write, opCtx);
            globalLock.emplace(opCtx, MODE_IX);
        } catch (const ExceptionFor<ErrorCodes::NotWritablePrimary>&) {
            LOGV2_DEBUG(11873700, 1, "Not primary, will skip replicated ident drops");
        }
    }

    struct ToDropEntry {
        IdentInfo* identInfo;
        DropExecution execution;
    };
    std::vector<ToDropEntry> toDrop;

    std::lock_guard lock(_dropMutex);
    {
        std::lock_guard lock(_mutex);
        for (auto& info : _untimestampedDrops) {
            if (info->isExpired(_engine, Timestamp())) {
                info->dropInProgress = true;
                toDrop.push_back({info, DropUnreplicated{}});
            }
        }
        auto timestampedDrops = [&](auto& drops, Timestamp ts) {
            for (auto& info : drops) {
                if (*getTimestamp(info->dropTime) >= ts)
                    return;
                // This collection/index satisfies the 'ts' requirement to be safe to drop, but we
                // must also check that there are no active operations remaining that still retain a
                // reference by which to access the collection/index data.
                if (info->isExpired(_engine, ts)) {
                    const DropExecution dropExecution = usesSchemaEpochs
                        ? DropExecution{DropAsReplicatedPrimary{}}
                        : DropExecution{DropUnreplicated{}};

                    info->dropInProgress = true;
                    toDrop.push_back({info, dropExecution});
                }
            }
        };
        // Only the primary can initiate timestamped ident drops, and secondaries only reap when not
        // using schema epochs.
        if (!usesSchemaEpochs || writeIntentGuard) {
            timestampedDrops(_oldestTimestampDrops, oldestTs);
            timestampedDrops(_stableTimestampDrops, stableTs);
        }
        if (toDrop.empty()) {
            LOGV2_DEBUG(8097401,
                        1,
                        "No drop-pending idents have expired",
                        "stableTimestamp"_attr = stableTs,
                        "oldestTimestamp"_attr = oldestTs,
                        "pendingIdentsCount"_attr = _dropPendingIdents.size());
            return;
        }
    }

    LOGV2(22260,
          "Removing drop-pending idents with drop timestamps before timestamp",
          "oldestTimestamp"_attr = oldestTs,
          "stableTimestamp"_attr = stableTs,
          "count"_attr = toDrop.size());

    for (size_t i = 0; i < toDrop.size(); ++i) {
        auto& [identInfo, execution] = toDrop[i];

        // Dropping tables can be expensive since it involves disk operations. If the table also
        // needs a checkpoint, that adds even more overhead.
        if (auto interruptStatus = opCtx->checkForInterruptNoAssert(); !interruptStatus.isOK()) {
            std::lock_guard lock(_mutex);
            for (; i < toDrop.size(); ++i) {
                toDrop[i].identInfo->dropInProgress = false;
            }
            uassertStatusOK(interruptStatus);
        }

        auto status = _tryToDrop(lock, opCtx, *identInfo, execution);
        if (status == ErrorCodes::ObjectIsBusy) {
            LOGV2_PROD_ONLY(6936300,
                            "Drop-pending ident is still in use",
                            "ident"_attr = identInfo->identName,
                            "dropTimestamp"_attr = identInfo->dropTime,
                            "error"_attr = status);
        } else if (status == ErrorCodes::LockBusy) {
            LOGV2(12865400,
                  "Drop-pending ident could not be locked. This typically means that a "
                  "checkpoint was accessing the table.",
                  "ident"_attr = identInfo->identName,
                  "dropTimestamp"_attr = identInfo->dropTime,
                  "error"_attr = status);
        } else if (status.isA<ErrorCategory::Interruption>()) {
            LOGV2(11873702,
                  "Interruption while dropping ident",
                  "ident"_attr = identInfo->identName,
                  "dropTimestamp"_attr = identInfo->dropTime,
                  "error"_attr = status);
        } else if (status == ErrorCodes::WriteConflict ||
                   status == ErrorCodes::TemporarilyUnavailable ||
                   status == ErrorCodes::TransactionTooLargeForCache) {
            // When replicating a drop as primary, the oplog write can transiently conflict.
            // The ident stays drop-pending and the whole drop is redone on a later pass.
            LOGV2(12716400,
                  "Storage was transiently unavailable while completing a replicated ident drop; "
                  "will retry on a later pass",
                  "ident"_attr = identInfo->identName,
                  "dropTimestamp"_attr = identInfo->dropTime,
                  "error"_attr = status);
        } else if (!status.isOK()) {
            LOGV2_FATAL_NOTRACE(51022,
                                "Failed to remove drop-pending ident",
                                "ident"_attr = identInfo->identName,
                                "dropTimestamp"_attr = identInfo->dropTime,
                                "error"_attr = status);
        }
    }
}

void KVDropPendingIdentReaper::rollbackDropsAfterStableTimestamp(Timestamp stableTimestamp) {
    std::lock_guard dropLock(_dropMutex);
    std::lock_guard stateLock(_mutex);
    _oldestTimestampDrops.erase(
        _oldestTimestampDrops.upper_bound(StorageEngine::OldestTimestamp{stableTimestamp}),
        _oldestTimestampDrops.end());
    _stableTimestampDrops.erase(
        _stableTimestampDrops.upper_bound(StorageEngine::StableTimestamp{stableTimestamp}),
        _stableTimestampDrops.end());
    absl::erase_if(_dropPendingIdents, [&](const auto& kv) {
        if (auto ts = getTimestamp(kv.second.dropTime)) {
            return *ts > stableTimestamp;
        }
        return false;
    });
    invariant(_oldestTimestampDrops.size() + _stableTimestampDrops.size() +
                  _untimestampedDrops.size() ==
              _dropPendingIdents.size());
}

Status KVDropPendingIdentReaper::immediatelyCompletePendingDrop(OperationContext* opCtx,
                                                                std::string_view ident) {
    // Acquiring _dropMutex is potentially expensive (it may involve waiting on IO being done on
    // another thread), so first check if the ident is known to the reaper without acquiring it.
    {
        std::lock_guard lock(_mutex);
        auto it = _dropPendingIdents.find(ident);
        if (it == _dropPendingIdents.end())
            return Status::OK();
        if (getTimestamp(it->second.dropTime) && it->second.dropTimeIsExact)
            return Status(ErrorCodes::ObjectIsBusy,
                          "Pending drop is timestamped so ident may still be in use");
    }

    for (size_t retries = 1;; ++retries) {
        // immediatelyCompletePendingDrop() should only be called on tables which were never present
        // in the catalog, so it should be impossible for the drop token to be live
        auto status = _immediatelyAttemptToCompletePendingDrop(
            opCtx, ident, DropUnreplicated{}, /*allowUnexpired=*/false);
        if (status != ErrorCodes::ObjectIsBusy) {
            invariant(status != ErrorCodes::LockBusy);
            return status;
        }

        if (auto interruptStatus = opCtx->checkForInterruptNoAssert(); !interruptStatus.isOK()) {
            return interruptStatus;
        }

        // This function is called on idents whose creation was rolled back. Despite that, there
        // could still be a transient reader on another thread due to the checkpointer touching
        // every table known to the storage engine. The checkpointer doesn't expose any hooks to
        // wait for it to complete, so just retry.
        logAndBackoff(10786000,
                      logv2::LogComponent::kStorage,
                      logv2::LogSeverity::Log(),
                      retries,
                      "Retrying immediate drop of drop-pending ident",
                      "ident"_attr = ident,
                      "error"_attr = status);
    }
}

Status KVDropPendingIdentReaper::immediatelyCompletePendingDropAtTimestamp(OperationContext* opCtx,
                                                                           std::string_view ident,
                                                                           Timestamp timestamp) {
    {
        std::lock_guard lock(_mutex);
        auto it = _dropPendingIdents.find(ident);
        if (it == _dropPendingIdents.end()) {
            LOGV2_WARNING(12079400,
                          "Ident not found in drop-pending registry during replicated drop; "
                          "assuming already dropped",
                          "ident"_attr = ident,
                          "timestamp"_attr = timestamp);
            return Status::OK();
        }

        const auto& info = it->second;
        auto dropTs = getTimestamp(info.dropTime);
        if (!dropTs) {
            return Status(ErrorCodes::BadValue,
                          "immediatelyCompletePendingDropAtTimestamp() cannot be used with "
                          "an untimestamped pending drop");
        }
        if (timestamp <= *dropTs) {
            return Status(ErrorCodes::ObjectIsBusy,
                          "Pending drop is not ready at the requested timestamp");
        }
    }

    for (size_t retries = 1;; ++retries) {
        auto status = _immediatelyAttemptToCompletePendingDrop(
            opCtx, ident, DropAsReplicatedApply{timestamp}, /*allowUnexpired=*/true);
        if (status != ErrorCodes::ObjectIsBusy) {
            invariant(status != ErrorCodes::LockBusy);
            return status;
        }

        if (auto interruptStatus = opCtx->checkForInterruptNoAssert(); !interruptStatus.isOK()) {
            return interruptStatus;
        }

        // The drop is replicated and applied on every node. Even though no other thread on this
        // node logically references the ident, a transient reader can still hold the WT data handle
        // (e.g. the disagg checkpoint installer reconfiguring per-table state). Backoff and retry.
        logAndBackoff(12611400,
                      logv2::LogComponent::kStorage,
                      logv2::LogSeverity::Log(),
                      retries,
                      "Retrying replicated drop of drop-pending ident",
                      "ident"_attr = ident,
                      "timestamp"_attr = timestamp,
                      "error"_attr = status);
    }
}

Status KVDropPendingIdentReaper::_immediatelyAttemptToCompletePendingDrop(
    OperationContext* opCtx,
    std::string_view ident,
    DropExecution dropExecution,
    bool allowUnexpired) {
    std::lock_guard dropLock(_dropMutex);
    IdentInfo* info = nullptr;
    {
        std::lock_guard stateLock(_mutex);
        auto it = _dropPendingIdents.find(ident);
        if (it == _dropPendingIdents.end()) {
            // While we held no mutexes another thread completed the drop on this ident
            return Status::OK();
        }
        info = &it->second;
        invariant(!info->dropInProgress);
        if (!info->dropToken.expired()) {
            invariant(allowUnexpired);
            return {ErrorCodes::ObjectIsBusy, "dropToken has not expired"};
        }
        info->dropInProgress = true;
    }

    return _tryToDrop(dropLock, opCtx, *info, dropExecution);
}

Status KVDropPendingIdentReaper::_tryToDrop(WithLock,
                                            OperationContext* opCtx,
                                            IdentInfo& identInfo,
                                            DropExecution dropExecution) {
    LOGV2_PROD_ONLY(22237,
                    "Completing drop for ident",
                    "ident"_attr = identInfo.identName,
                    "dropTimestamp"_attr = identInfo.dropTime);

    const auto& provider = rss::ReplicatedStorageService::get(opCtx).getPersistenceProvider();

    auto status = std::visit(
        OverloadedVisitor{
            [&](const DropAsReplicatedPrimary&) -> Status {
                if (MONGO_unlikely(skipCompletingReplicatedPrimaryIdentDrop.shouldFail())) {
                    // ObjectIsBusy is the most "routine" error that leaves the ident drop pending
                    return Status(ErrorCodes::ObjectIsBusy,
                                  "skipCompletingReplicatedPrimaryIdentDrop failpoint enabled");
                }

                // We cannot handle the case where the stepdown cutoff is set in between when we
                // drop a table and when we commit, as we can't roll back the drop but we also can't
                // replicate the drop at the correct timestamp. As a result we must block setting
                // the stepdown cutoff for the entire drop process.
                auto stepdownLock = _engine->lockStepDown();

                WriteUnitOfWork wuow(opCtx);
                repl::OpTime reservedIdentDropTimestamp;

                try {
                    opCtx->getServiceContext()->getOpObserver()->onReplicatedIdentDrop(
                        opCtx, identInfo.identName, reservedIdentDropTimestamp);
                    invariant(!reservedIdentDropTimestamp.isNull());
                } catch (const DBException& ex) {
                    // Writing the oplog entry can transiently fail due to cache pressure or
                    // interruption due to repl state changing. We haven't dropped the table yet, so
                    // errors here can simply roll back the transaction and try again later.
                    return ex.toStatus();
                }

                const uint64_t schemaEpoch =
                    provider.getSchemaEpochForTimestamp(reservedIdentDropTimestamp.getTimestamp());
                const bool waitForLocks = false;
                auto s = _engine->dropIdent(*shard_role_details::getRecoveryUnit(opCtx),
                                            identInfo.identName,
                                            ident::isCollectionIdent(identInfo.identName),
                                            schemaEpoch,
                                            waitForLocks);
                if (!s.isOK()) {
                    // Similarly dropIdent() is allowed to transiently fail due to things like a
                    // reader still existing even though they should have all expired, or WiredTiger
                    // internally touching the table as part of something like checkpointing.
                    // dropIdent() is required to have not actually dropped anything if it returns
                    // failure, so we can roll back and try again later.
                    return s;
                }

                try {
                    wuow.commit();
                } catch (const DBException& ex) {
                    // It should be impossible for commit() to fail: no write conflicts are possible
                    // for a plain insert into the oplog, cache pressure manifests as an error when
                    // opening a cursor and not on commit, we're blocking stepdown, and committing
                    // doesn't check for interruption. If something does go wrong and the commit
                    // fails, the only mechanism we have for rolling back the drop is aborting the
                    // process and starting over from the most recent commit which still has the
                    // ident.
                    LOGV2_FATAL(
                        13526300,
                        "Committing a replicated drop unexpectedly failed. It should not be "
                        "possible for this to happen, and this is not a recoverable state.",
                        "ident"_attr = identInfo.identName,
                        "error"_attr = ex);
                }

                return Status::OK();
            },
            [&](const DropAsReplicatedApply& mode) -> Status {
                const uint64_t schemaEpoch = provider.getSchemaEpochForTimestamp(mode.timestamp);
                return _engine->dropIdent(*shard_role_details::getRecoveryUnit(opCtx),
                                          identInfo.identName,
                                          ident::isCollectionIdent(identInfo.identName),
                                          schemaEpoch);
            },
            [&](const DropUnreplicated&) -> Status {
                return _engine->dropIdent(*shard_role_details::getRecoveryUnit(opCtx),
                                          identInfo.identName,
                                          ident::isCollectionIdent(identInfo.identName),
                                          boost::none);
            }},
        dropExecution);

    if (!status.isOK()) {
        std::lock_guard lock(_mutex);
        identInfo.dropInProgress = false;
        return status;
    }

    LOGV2(6776600,
          "The ident was successfully dropped",
          "ident"_attr = identInfo.identName,
          "dropTimestamp"_attr = identInfo.dropTime);

    auto removeTimestamped = [&](auto& drops, auto dropTime) {
        auto [begin, end] = drops.equal_range(dropTime);
        for (auto it = begin; it != end; ++it) {
            if (*it == &identInfo) {
                drops.erase(it);
                return true;
            }
        }
        return false;
    };

    std::lock_guard<std::mutex> lock(_mutex);
    bool found = visit(OverloadedVisitor{
                           [&](StorageEngine::OldestTimestamp dropTs) {
                               return removeTimestamped(_oldestTimestampDrops, dropTs);
                           },
                           [&](StorageEngine::StableTimestamp dropTs) {
                               return removeTimestamped(_stableTimestampDrops, dropTs);
                           },
                           [&](auto) {
                               auto it = std::find(_untimestampedDrops.begin(),
                                                   _untimestampedDrops.end(),
                                                   &identInfo);
                               if (it != _untimestampedDrops.end()) {
                                   _untimestampedDrops.erase(it);
                                   return true;
                               }
                               return false;
                           },
                       },
                       identInfo.dropTime);

    if (found && _dropPendingIdents.erase(identInfo.identName) == 1) {
        return status;
    }

    // If we get here then the ident was removed from _dropPendingIdents while we were dropping
    // the ident. The only way to remove idents without dropping them is
    // rollbackDropsAfterStableTimestamp(), and since that is called specifically to prevent
    // dropping idents it'd be a major problem if it's called while we're in the middle of reaping.
    LOGV2_FATAL(10786001,
                "Did not find ident in _dropPendingIdents after dropping ident, indicating that "
                "illegal concurrent operations occurred",
                "ident"_attr = identInfo.identName);
}

}  // namespace mongo
