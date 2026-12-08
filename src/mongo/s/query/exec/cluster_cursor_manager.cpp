// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0


#include "mongo/s/query/exec/cluster_cursor_manager.h"

#include "mongo/base/error_codes.h"
#include "mongo/db/auth/authorization_manager.h"
#include "mongo/db/auth/authorization_session.h"
#include "mongo/db/change_stream_metrics_util.h"
#include "mongo/db/curop.h"
#include "mongo/db/cursor_in_use_info.h"
#include "mongo/db/memory_tracking/operation_memory_usage_tracker.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/pipeline/end_of_transaction_rebuild_state.h"
#include "mongo/db/query/client_cursor/generic_cursor_utils.h"
#include "mongo/db/query/query_execution_knobs_gen.h"
#include "mongo/db/query/query_integration_knobs_gen.h"
#include "mongo/db/query/query_optimization_knobs_gen.h"
#include "mongo/db/query/query_settings/query_settings_context.h"
#include "mongo/db/session/kill_sessions_common.h"
#include "mongo/db/session/logical_session_cache.h"
#include "mongo/logv2/log.h"
#include "mongo/platform/atomic.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/clock_source.h"
#include "mongo/util/str.h"

#include <string_view>
#include <type_traits>

#include <absl/container/node_hash_map.h>
#include <absl/container/node_hash_set.h>
#include <boost/cstdint.hpp>
#include <boost/optional/optional.hpp>


#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQuery


namespace mongo {

namespace {

namespace change_stream_metrics {
// The OTEL metric "serverStatus.metrics.changeStreams.cursor.open.pinned" for the currently active
// cursors in the mongoS process.
auto& gCursorsOpenPinned = change_stream::createCursorsOpenPinned();
}  // namespace change_stream_metrics

//
// Helpers to construct a user-friendly error Status from a cursorId.
//

Status cursorNotFoundStatus(CursorId cursorId) {
    return {ErrorCodes::CursorNotFound,
            str::stream() << "Cursor not found (id: " << cursorId << ")."};
}

Status cursorInUseStatus(CursorId cursorId, std::string_view commandUsingCursor) {
    std::string reason = str::stream() << "Cursor already in use (id: " << cursorId << ").";
    if (!commandUsingCursor.empty()) {
        return {CursorInUseInfo(commandUsingCursor), std::move(reason)};
    } else {
        return {ErrorCodes::CursorInUse, std::move(reason)};
    }
}

// TODO SPM-4207 This function should not need to take a CursorId and a namespace, when it already
// takes a cursor.
GenericCursor cursorToGenericCursor(ClusterClientCursor* cursor,
                                    CursorId cursorId,
                                    const NamespaceString& nss) {
    invariant(cursor);
    GenericCursor gc;
    gc.setCursorId(cursorId);
    gc.setNs(nss);
    gc.setLsid(cursor->getLsid());
    gc.setTxnNumber(cursor->getTxnNumber());
    gc.setNDocsReturned(cursor->getNumReturnedSoFar());
    gc.setTailable(cursor->isTailable());
    gc.setAwaitData(cursor->isTailableAndAwaitData());
    auto originatingCommand = cursor->getOriginatingCommand();
    if (cursor->shouldOmitDiagnosticInformation() && !originatingCommand.isEmpty()) {
        gc.setRedacted(true);
    }
    gc.setOriginatingCommand(std::move(originatingCommand));
    gc.setLastAccessDate(cursor->getLastUseDate());
    gc.setCreatedDate(cursor->getCreatedDate());
    gc.setNBatchesReturned(cursor->getNBatches());
    if (auto memoryTracker = cursor->getMemoryUsageTracker()) {
        if (auto inUseTrackedMemBytes = memoryTracker->inUseTrackedMemoryBytes()) {
            gc.setInUseTrackedMemBytes(inUseTrackedMemBytes);
        }
        if (auto peakTrackedMemBytes = memoryTracker->peakTrackedMemoryBytes()) {
            gc.setPeakTrackedMemBytes(peakTrackedMemBytes);
        }
    }
    if (cursor->isChangeStreamCursor()) {
        gc.setChangeStreams(cursor->getChangeStreamMetrics());
    }
    return gc;
}

}  // namespace

/* Explicit instantiation of the templates to have available for linker. */
template Status ClusterCursorManager::checkAuthCursor<AuthzCheckFnInputType>(
    OperationContext* opCtx, CursorId cursorId, AuthzCheckFn func);

template Status ClusterCursorManager::checkAuthCursor<ReleaseMemoryAuthzCheckFnInputType>(
    OperationContext* opCtx, CursorId cursorId, ReleaseMemoryAuthzCheckFn func);

template Status ClusterCursorManager::checkAuthCursor<KillCursorAuthzCheckFnInputType>(
    OperationContext* opCtx, CursorId cursorId, KillCursorAuthzCheckFn func);

template StatusWith<ClusterCursorManager::PinnedCursor>
ClusterCursorManager::checkOutCursor<AuthzCheckFnInputType>(CursorId cursorId,
                                                            OperationContext* opCtx,
                                                            AuthzCheckFn authChecker,
                                                            AuthCheck checkSessionAuth,
                                                            std::string_view commandName,
                                                            bool pinsSinceRegistration);

template StatusWith<ClusterCursorManager::PinnedCursor> ClusterCursorManager::checkOutCursor<
    ReleaseMemoryAuthzCheckFnInputType>(CursorId cursorId,
                                        OperationContext* opCtx,
                                        ReleaseMemoryAuthzCheckFn authChecker,
                                        AuthCheck checkSessionAuth,
                                        std::string_view commandName,
                                        bool pinsSinceRegistration);


ClusterCursorManager::PinnedCursor::PinnedCursor(ClusterCursorManager* manager,
                                                 ClusterClientCursorGuard&& cursorGuard,
                                                 const NamespaceString& nss,
                                                 CursorId cursorId)
    : _manager(manager), _cursor(cursorGuard.releaseCursor()), _nss(nss), _cursorId(cursorId) {
    invariant(_manager);
    tassert(11052323,
            "Unexpected zero value for cursor id",
            _cursorId != 0);  // Zero is not a valid cursor id.
}

ClusterCursorManager::PinnedCursor::~PinnedCursor() {
    if (_cursor) {
        // The underlying cursor has not yet been returned.
        returnAndKillCursor();
    }
}

ClusterCursorManager::PinnedCursor::PinnedCursor(PinnedCursor&& other)
    : _manager(std::move(other._manager)),
      _cursor(std::move(other._cursor)),
      _nss(std::move(other._nss)),
      _cursorId(std::move(other._cursorId)) {}

ClusterCursorManager::PinnedCursor& ClusterCursorManager::PinnedCursor::operator=(
    ClusterCursorManager::PinnedCursor&& other) {
    if (_cursor) {
        // The underlying cursor has not yet been returned.
        returnAndKillCursor();
    }
    _manager = std::move(other._manager);
    _cursor = std::move(other._cursor);
    _nss = std::move(other._nss);
    _cursorId = std::move(other._cursorId);
    return *this;
}

bool ClusterCursorManager::PinnedCursor::returnCursor(CursorState cursorState) {
    tassert(11052324, "PinnedCursor does not own a cursor", _cursor);
    // Note that unpinning a cursor transfers ownership of the underlying ClusterClientCursor object
    // back to the manager.
    const bool removed = _manager->checkInCursor(std::move(_cursor), _cursorId, cursorState);
    *this = PinnedCursor();
    return removed;
}

void ClusterCursorManager::PinnedCursor::detachCursorKeepingEntry() {
    tassert(13878234, "PinnedCursor does not own a cursor", _cursor);
    // Kill the old cursor but leave its entry registered and in-use, so a concurrent killCursors or
    // getMore finds it in-use rather than as CursorNotFound; the forced-id registration reuses it.
    auto* opCtx = _cursor->getCurrentOperationContext();
    tassert(13878233, "cursor is not attached to an operation", opCtx);
    // This cursor bypasses 'checkInCursor()', the only place that lowers the pinned change stream
    // cursor gauge; lower it here to avoid leaking a count per rebuild.
    if (_cursor->isChangeStreamCursor()) {
        change_stream_metrics::gCursorsOpenPinned.add(-1);
    }
    _cursor->kill(opCtx);
    _cursor.reset();
    _manager = nullptr;
    _cursorId = 0;
}

CursorId ClusterCursorManager::PinnedCursor::getCursorId() const {
    return _cursorId;
}

GenericCursor ClusterCursorManager::PinnedCursor::toGenericCursor() const {
    return cursorToGenericCursor(_cursor.get(), getCursorId(), _nss);
}

void ClusterCursorManager::PinnedCursor::returnAndKillCursor() {
    tassert(11052325, "PinnedCursor does not own a cursor", _cursor);

    // Return the cursor as exhausted so that it's deleted immediately.
    returnCursor(CursorState::Exhausted);
}

ClusterCursorManager::ClusterCursorManager(ClockSource* clockSource)
    : _clockSource(clockSource),
      _randomSeed(SecureRandom().nextInt64()),
      _pseudoRandom(_randomSeed) {
    invariant(_clockSource);
}

ClusterCursorManager::~ClusterCursorManager() {
    invariant(_cursorEntryMap.empty());
}

void ClusterCursorManager::shutdown(OperationContext* opCtx) {
    {
        std::lock_guard<std::mutex> lk(_mutex);
        _inShutdown = true;
    }
    killAllCursors(opCtx);
}

std::pair<CursorId, ClusterCursorManager::CursorEntryMap::iterator>
ClusterCursorManager::_resolveRegistrationCursorId(WithLock, OperationContext* opCtx) {
    // A forced id lets a caller that must preserve an existing cursor id keep the id the client
    // already knows; the detaching operation leaves a registered, in-use placeholder there. Any
    // other forced id must be free. The placeholder's iterator is returned so that reading its
    // identity and replacing it below reuse it instead of looking the id up again. Nothing is
    // inserted into the map in between, so the iterator stays valid.
    if (auto forcedCursorId = takeForcedCursorId(opCtx)) {
        const CursorId id = *forcedCursorId;
        auto placeholderIt = _cursorEntryMap.find(id);
        if (placeholderIt != _cursorEntryMap.end()) {
            tassert(13878235,
                    "forced cursor id is held by an unexpected entry",
                    placeholderIt->second.getOperationUsingCursor() == opCtx &&
                        !placeholderIt->second.ownsCursor());
        }
        return {id, placeholderIt};
    }

    return {generic_cursor::allocateCursorId(
                [&](CursorId candidate) -> bool { return _cursorEntryMap.count(candidate) == 0; },
                _pseudoRandom),
            _cursorEntryMap.end()};
}

StatusWith<CursorId> ClusterCursorManager::registerCursor(
    OperationContext* opCtx,
    std::unique_ptr<ClusterClientCursor> cursor,
    const NamespaceString& nss,
    CursorType cursorType,
    CursorLifetime cursorLifetime,
    const boost::optional<UserName>& authenticatedUser) {
    // Read the clock out of the lock.
    const auto now = _clockSource->now();

    std::unique_lock<std::mutex> lk(_mutex);

    if (_inShutdown) {
        lk.unlock();
        cursor->kill(opCtx);
        return Status(ErrorCodes::ShutdownInProgress,
                      "Cannot register new cursors as we are in the process of shutting down");
    }

    tassert(11052326, "Cursor not available", cursor);
    cursor->setLeftoverMaxTimeMicros(opCtx->getRemainingMaxTimeMicros());

    auto [cursorId, placeholderIt] = _resolveRegistrationCursorId(lk, opCtx);

    // At most one ClusterClientCursor should be registered per aggregate. If that changes, this
    // must switch to co-owning OperationMemoryUsageTracker::getOwningIfExists() and would have to
    // clear _opCtx before parking reference on the cursor to avoid a dangling _opCtx.
    cursor->setMemoryUsageTracker(OperationMemoryUsageTracker::detachFromOpCtxIfAvailable(opCtx));

    // A transparent rebuild replaces the placeholder left by 'detachCursorKeepingEntry' in
    // place. The replacement continues the same logical cursor, so it keeps the placeholder's
    // identity: the client that opened the stream and the operation that created it. Stamping the
    // rebuilding getMore's identity instead would relabel the cursor, so 'killOperations' by
    // operation key or disconnect cleanup by client UUID would no longer find it.
    boost::optional<OperationKey> opKey = opCtx->getOperationKey();
    UUID clientUUID = opCtx->getClient()->getUUID();
    if (placeholderIt != _cursorEntryMap.end()) {
        opKey = placeholderIt->second.getOperationKey();
        clientUUID = placeholderIt->second.originatingClientUuid();
    }

    // Create a new CursorEntry and register it in the CursorEntryContainer's map.
    CursorEntry newEntry(std::move(cursor),
                         cursorType,
                         cursorLifetime,
                         now,
                         authenticatedUser,
                         clientUUID,
                         opKey,
                         nss,
                         opCtx);
    if (placeholderIt != _cursorEntryMap.end()) {
        // Overwrite in place so a kill that arrived during the rebuild is not lost. Carry the
        // placeholder's kill onto the replacement: the rebuilding operation may lose its
        // re-checkout to a concurrent getMore, which would otherwise leave the replacement open
        // even though a kill was requested.
        if (placeholderIt->second.killRequested() || placeholderIt->second.isKillPending()) {
            newEntry.markKillRequested();
        }
        placeholderIt->second = std::move(newEntry);
        return cursorId;
    }
    auto emplaceResult = _cursorEntryMap.emplace(cursorId, std::move(newEntry));
    tassert(11052327,
            fmt::format("A CursorEntry already exists in the map for the CursorId {}", cursorId),
            emplaceResult.second);

    return cursorId;
}

template <typename T>
StatusWith<ClusterCursorManager::PinnedCursor> ClusterCursorManager::checkOutCursor(
    CursorId cursorId,
    OperationContext* opCtx,
    std::function<Status(T)> authChecker,
    AuthCheck checkSessionAuth,
    std::string_view commandName,
    bool pinsSinceRegistration) {

    std::lock_guard<std::mutex> lk(_mutex);

    if (_inShutdown) {
        return Status(ErrorCodes::ShutdownInProgress,
                      "Cannot check out cursor as we are in the process of shutting down");
    }

    CursorEntry* entry = _getEntry(lk, cursorId);
    if (!entry) {
        return cursorNotFoundStatus(cursorId);
    }

    auto authCheckStatus = AuthzCheckPolicy<T>::authzCheck(entry, authChecker);
    if (!authCheckStatus.isOK()) {
        return authCheckStatus.withContext(str::stream()
                                           << "cursor id " << cursorId
                                           << " was not created by the authenticated user");
    }

    if (checkSessionAuth == kCheckSession) {
        const auto cursorPrivilegeStatus = checkCursorSessionPrivilege(opCtx, entry->getLsid());
        if (!cursorPrivilegeStatus.isOK()) {
            return cursorPrivilegeStatus;
        }
    }

    if (entry->getOperationUsingCursor()) {
        return cursorInUseStatus(cursorId, entry->getCommandUsingCursor());
    }

    auto cursorGuard = entry->releaseCursor(opCtx, commandName, pinsSinceRegistration);

    // We use pinning of a cursor as a proxy for active, user-initiated use of a cursor. Therefore,
    // we pass down to the logical session cache and vivify the record (updating last use).
    if (cursorGuard->getLsid()) {
        auto vivifyCursorStatus =
            LogicalSessionCache::get(opCtx)->vivify(opCtx, cursorGuard->getLsid().value());
        if (!vivifyCursorStatus.isOK()) {
            return vivifyCursorStatus;
        }
    }
    cursorGuard->reattachToOperationContext(opCtx);

    auto* curOp = CurOp::get(opCtx);
    {
        // setQueryShapeHash() below acquires the Client lock, which is the reverse order of
        // reportDebugInfo() (Client lock, then this lock), so release this lock before it.
        auto debugInfoLock = curOp->lockCrossThreadDebugInfo();
        curOp->debug().planCacheShapeHash = cursorGuard->getPlanCacheShapeHash();
    }
    curOp->debug().getQueryStatsInfo().keyHash = cursorGuard->getQueryStatsKeyHash();
    curOp->debug().setQueryShapeHash(opCtx, cursorGuard->getQueryShapeHash());
    curOp->debug().setQuerySettings(opCtx, cursorGuard->getQuerySettings());

    // getMore does not resolve query settings on its own, but knobs read while serving the cursor
    // (for example the end-of-transaction backfill knobs) must observe the settings the cursor was
    // opened with. Install them on the operation so knob overrides are applied there too.
    // TODO SERVER-141096 Manage query lifespans for cluster cursors.
    const auto& settings = cursorGuard->getQuerySettings();
    // Replace the state on every checkout: several cursors can be checked out on one operation,
    // and a cursor without overrides must not inherit a previous cursor's settings.
    auto& querySettingsState =
        query_settings::query_settings_details::getQuerySettingsStateForOp(opCtx);
    if (settings.getQueryKnobs() || settings.getQueryFramework()) {
        querySettingsState = settings;
    } else {
        querySettingsState = query_settings::query_settings_details::Empty{};
    }

    OperationMemoryUsageTracker::attachToOpCtxIfAvailable(opCtx,
                                                          cursorGuard->releaseMemoryUsageTracker());

    if (cursorGuard->isChangeStreamCursor()) {
        change_stream_metrics::gCursorsOpenPinned.add(1);
    }
    return PinnedCursor(this, std::move(cursorGuard), entry->getNamespace(), cursorId);
}

StatusWith<ClusterCursorManager::PinnedCursor> ClusterCursorManager::checkOutCursorNoAuthCheck(
    CursorId cursorId, OperationContext* opCtx, std::string_view commandName) {
    std::lock_guard<std::mutex> lk(_mutex);

    if (_inShutdown) {
        return Status(ErrorCodes::ShutdownInProgress,
                      "Cannot check out cursor as we are in the process of shutting down");
    }

    CursorEntry* entry = _getEntry(lk, cursorId);
    if (!entry) {
        return cursorNotFoundStatus(cursorId);
    }

    if (entry->getOperationUsingCursor()) {
        return cursorInUseStatus(cursorId, entry->getCommandUsingCursor());
    }

    auto cursorGuard = entry->releaseCursor(opCtx, commandName);
    cursorGuard->reattachToOperationContext(opCtx);
    OperationMemoryUsageTracker::attachToOpCtxIfAvailable(opCtx,
                                                          cursorGuard->releaseMemoryUsageTracker());

    return PinnedCursor(this, std::move(cursorGuard), entry->getNamespace(), cursorId);
}

bool ClusterCursorManager::checkInCursor(std::unique_ptr<ClusterClientCursor> cursor,
                                         CursorId cursorId,
                                         CursorState cursorState,
                                         bool isReleaseMemory) {
    tassert(11052328, "Cursor not available", cursor);
    // Read the clock out of the lock.
    const auto now = _clockSource->now();

    // Detach the cursor from the operation which had checked it out.
    OperationContext* opCtx = cursor->getCurrentOperationContext();
    invariant(opCtx);
    cursor->detachFromOperationContext();
    if (!isReleaseMemory) {
        cursor->setLastUseDate(now);
    }

    std::unique_lock<std::mutex> lk(_mutex);

    CursorEntry* entry = _getEntry(lk, cursorId);
    invariant(entry);

    // killPending will be true if killCursor() was called while the cursor was in use, or if a
    // kill recorded on the entry survived an in-place rebuild replacement (see
    // CursorEntry::killRequested()).
    const bool killPending = entry->isKillPending() || entry->killRequested();

    if (!isReleaseMemory) {
        entry->setLastActive(now);
    }

    if (cursorState == CursorState::NotExhausted && !killPending) {
        cursor->setMemoryUsageTracker(
            OperationMemoryUsageTracker::detachFromOpCtxIfAvailable(opCtx));
    }

    if (cursor->isChangeStreamCursor()) {
        change_stream_metrics::gCursorsOpenPinned.add(-1);
    }

    entry->returnCursor(std::move(cursor));

    if (cursorState == CursorState::NotExhausted && !killPending && !entry->removeOnReturn()) {
        // The caller may need the cursor again.
        return false;
    }

    // After detaching the cursor, the entry will be destroyed.
    entry = nullptr;
    detachAndKillCursor(std::move(lk), opCtx, cursorId);
    return true;
}

template <typename T>
Status ClusterCursorManager::checkAuthCursor(OperationContext* opCtx,
                                             CursorId cursorId,
                                             std::function<Status(T)> authChecker) {
    std::lock_guard<std::mutex> lk(_mutex);
    auto entry = _getEntry(lk, cursorId);

    if (!entry) {
        return cursorNotFoundStatus(cursorId);
    }

    return AuthzCheckPolicy<T>::authzCheck(entry, authChecker);
}

void ClusterCursorManager::killOperationUsingCursor(WithLock, CursorEntry* entry) {
    invariant(entry->getOperationUsingCursor());
    // Interrupt any operation currently using the cursor.
    OperationContext* opUsingCursor = entry->getOperationUsingCursor();
    LOGV2_DEBUG(8928412,
                2,
                "Killing operation using cursor",
                "operationId"_attr = opUsingCursor->getOpID());

    ClientLock lk(opUsingCursor->getClient());
    opUsingCursor->getServiceContext()->killOperation(lk, opUsingCursor, ErrorCodes::CursorKilled);

    // Don't delete the cursor, as an operation is using it. It will be cleaned up when the
    // operation is done.
}

Status ClusterCursorManager::killCursor(OperationContext* opCtx, CursorId cursorId) {
    KillCursorAuthzCheckFn passingAuthChecker = [](const KillCursorAuthzCheckFnInput&) -> Status {
        return Status::OK();
    };
    return _killCursor(opCtx, cursorId, passingAuthChecker);
}

Status ClusterCursorManager::killCursorWithAuthCheck(OperationContext* opCtx,
                                                     CursorId cursorId,
                                                     KillCursorAuthzCheckFn authChecker) {
    return _killCursor(opCtx, cursorId, std::move(authChecker));
}

void ClusterCursorManager::removeDetachedPlaceholder(OperationContext* opCtx, CursorId cursorId) {
    std::unique_lock<std::mutex> lk(_mutex);

    auto it = _cursorEntryMap.find(cursorId);
    if (it == _cursorEntryMap.end()) {
        return;
    }
    auto& entry = it->second;

    // Another operation is using the entry. If it only touched the replacement without taking it
    // over (for example 'releaseMemory'), the entry is orphaned; mark it for removal on return.
    // Only this operation's own replacement is orphaned: a concurrent operation's rebuild can
    // overwrite this operation's placeholder in place under the same id with its own replacement,
    // which this operation's cleanup must not remove.
    if (entry.getOperationUsingCursor() != nullptr && entry.getOperationUsingCursor() != opCtx) {
        if (!entry.pinnedSinceRegistration() && entry.getRegistrationOwner() == opCtx) {
            entry.markRemoveOnReturn();
        }
        return;
    }

    // Still the placeholder this operation left behind.
    if (!entry.ownsCursor()) {
        _cursorEntryMap.erase(it);
        return;
    }

    // Another operation pinned and returned the replacement; leave it registered and usable.
    if (entry.pinnedSinceRegistration()) {
        return;
    }

    // The replacement belongs to the operation that registered it. A concurrent operation's rebuild
    // can overwrite this operation's placeholder in place under the same id with its own
    // replacement; this operation's cleanup must not remove that replacement.
    if (entry.getRegistrationOwner() != opCtx) {
        return;
    }

    // The rebuild failed after registering this replacement and no operation pinned it. The client
    // will not close it and change stream cursors are not timed out, so kill and remove it rather
    // than leak it. This also covers a replacement touched only by a transient pin (for example
    // 'releaseMemory'), whose reply may be stale.
    auto detachedCursorGuard = entry.releaseCursor(opCtx);
    _cursorEntryMap.erase(it);
    lk.unlock();
    detachedCursorGuard->kill(opCtx);
}

Status ClusterCursorManager::_killCursor(OperationContext* opCtx,
                                         CursorId cursorId,
                                         KillCursorAuthzCheckFn authChecker) {
    invariant(opCtx);

    std::unique_lock<std::mutex> lk(_mutex);

    CursorEntry* entry = _getEntry(lk, cursorId);
    if (!entry) {
        return cursorNotFoundStatus(cursorId);
    }

    auto authCheckStatus = authChecker({entry->getNamespace(), entry->getAuthenticatedUser()});
    if (!authCheckStatus.isOK()) {
        return authCheckStatus.withContext(str::stream()
                                           << "cursor id " << cursorId
                                           << " was not created by the authenticated user");
    }

    generic_cursor::validateKillInTransaction(
        opCtx, cursorId, entry->getLsid(), entry->getTxnNumber());

    // Interrupt any operation currently using the cursor, unless if it's the current operation.
    OperationContext* opUsingCursor = entry->getOperationUsingCursor();
    if (opUsingCursor) {
        // The caller shouldn't need to call killCursor on their own cursor.
        tassert(11052329, "Cannot call killCursor() on your own cursor", opUsingCursor != opCtx);
        // Record the kill on the entry, not only on the operation using the cursor. The operation
        // may never return the cursor (for example, a rebuild that loses its re-checkout to a
        // concurrent getMore), and an in-place rebuild replacement does not carry the interrupted
        // operation's state; the recorded kill makes whoever returns the replacement close it.
        entry->markKillRequested();
        killOperationUsingCursor(lk, entry);
        return Status::OK();
    }
    // No one is using the cursor, so we destroy it.
    detachAndKillCursor(std::move(lk), opCtx, cursorId);

    // We no longer hold the lock here.

    return Status::OK();
}

void ClusterCursorManager::detachAndKillCursor(std::unique_lock<std::mutex> lk,
                                               OperationContext* opCtx,
                                               CursorId cursorId) {
    LOGV2_DEBUG(8928411, 2, "Detaching and killing cursor", "cursorId"_attr = cursorId);
    auto detachedCursorGuard = _detachCursor(lk, opCtx, cursorId);
    tassert(11052330,
            str::stream() << "Unexpected error " << detachedCursorGuard.getStatus()
                          << " while detaching cursor",
            detachedCursorGuard.getStatus().isOK());

    // Deletion of the cursor can happen out of the lock.
    lk.unlock();
    detachedCursorGuard.getValue()->kill(opCtx);
}

std::size_t ClusterCursorManager::killMortalCursorsInactiveSince(OperationContext* opCtx,
                                                                 Date_t cutoff) {
    auto cursorsKilled =
        killCursorsSatisfying(opCtx, [cutoff](CursorId cursorId, const CursorEntry& entry) -> bool {
            if (entry.getLifetimeType() == CursorLifetime::Immortal ||
                entry.getOperationUsingCursor() ||
                (entry.getLsid() && !enableTimeoutOfInactiveSessionCursors.load())) {
                return false;
            }

            bool res = entry.getLastActive() <= cutoff;

            if (res) {
                LOGV2(22837,
                      "Cursor timed out",
                      "cursorId"_attr = cursorId,
                      "idleSince"_attr = entry.getLastActive().toString());
            }

            return res;
        });

    _cursorsTimedOut.fetchAndAddRelaxed(cursorsKilled);

    return cursorsKilled;
}

void ClusterCursorManager::killAllCursors(OperationContext* opCtx) {
    killCursorsSatisfying(opCtx, [](CursorId, const CursorEntry&) -> bool { return true; });
}

std::size_t ClusterCursorManager::killCursorsSatisfying(
    OperationContext* opCtx, const std::function<bool(CursorId, const CursorEntry&)>& pred) {
    invariant(opCtx);
    std::unique_lock<std::mutex> lk(_mutex);
    std::size_t nKilled = 0;

    std::vector<ClusterClientCursorGuard> cursorsToDestroy;
    auto cursorIdEntryIt = _cursorEntryMap.begin();
    while (cursorIdEntryIt != _cursorEntryMap.end()) {
        auto cursorId = cursorIdEntryIt->first;
        auto& entry = cursorIdEntryIt->second;

        if (!pred(cursorId, entry)) {
            ++cursorIdEntryIt;
            continue;
        }

        ++nKilled;

        LOGV2_DEBUG(8928413, 2, "Killing cursor", "cursorId"_attr = cursorId);

        if (entry.getOperationUsingCursor()) {
            // Mark the OperationContext using the cursor as killed, and move on.
            entry.markKillRequested();
            killOperationUsingCursor(lk, &entry);
            ++cursorIdEntryIt;
            continue;
        }

        cursorsToDestroy.push_back(entry.releaseCursor(opCtx));

        // Destroy the entry and set the iterator to the next element.
        _cursorEntryMap.erase(cursorIdEntryIt++);
    }

    // Ensure cursors are killed outside the lock, as killing may require waiting for callbacks to
    // finish.
    lk.unlock();

    for (auto&& cursorGuard : cursorsToDestroy) {
        tassert(11052331, "Expected valid cursor", cursorGuard);
        cursorGuard->kill(opCtx);
    }

    return nKilled;
}

size_t ClusterCursorManager::cursorsTimedOut() const {
    return _cursorsTimedOut.loadRelaxed();
}

auto ClusterCursorManager::getOpenCursorStats() const -> OpenCursorStats {
    OpenCursorStats stats{};
    std::lock_guard lk(_mutex);
    for (auto&& [cursorId, entry] : _cursorEntryMap) {
        if (entry.isKillPending())
            continue;
        if (entry.getOperationUsingCursor())
            ++stats.pinned;
        switch (entry.getCursorType()) {
            case CursorType::SingleTarget:
                ++stats.singleTarget;
                break;
            case CursorType::MultiTarget:
                ++stats.multiTarget;
                break;
            case CursorType::QueuedData:
                ++stats.queuedData;
                break;
        }
    }
    return stats;
}

void ClusterCursorManager::appendActiveSessions(LogicalSessionIdSet* lsids) const {
    std::lock_guard<std::mutex> lk(_mutex);

    for (auto&& [cursorId, entry] : _cursorEntryMap) {
        if (entry.isKillPending()) {
            // Don't include sessions for killed cursors.
            continue;
        }

        auto lsid = entry.getLsid();
        if (lsid) {
            lsids->insert(*lsid);
        }
    }
}

GenericCursor ClusterCursorManager::CursorEntry::cursorToGenericCursor(
    CursorId cursorId, const NamespaceString& ns) const {
    GenericCursor gc = ::mongo::cursorToGenericCursor(_cursor.get(), cursorId, ns);
    gc.setNoCursorTimeout(getLifetimeType() == CursorLifetime::Immortal);
    return gc;
}

std::vector<GenericCursor> ClusterCursorManager::getIdleCursors(
    const OperationContext* opCtx, MongoProcessInterface::CurrentOpUserMode userMode) const {
    std::vector<GenericCursor> cursors;

    std::lock_guard<std::mutex> lk(_mutex);

    AuthorizationSession* ctxAuth = AuthorizationSession::get(opCtx->getClient());

    for (auto&& [cursorId, entry] : _cursorEntryMap) {
        // If auth is enabled, and userMode is allUsers, check if the current user has
        // permission to see this cursor.
        if (AuthorizationManager::get(opCtx->getService())->isAuthEnabled() &&
            userMode == MongoProcessInterface::CurrentOpUserMode::kExcludeOthers &&
            !ctxAuth->isCoauthorizedWith(entry.getAuthenticatedUser())) {
            continue;
        }
        if (entry.isKillPending() || entry.getOperationUsingCursor()) {
            // Don't include sessions for killed or pinned cursors.
            continue;
        }

        cursors.emplace_back(entry.cursorToGenericCursor(cursorId, entry.getNamespace()));
    }


    return cursors;
}

std::pair<Status, int> ClusterCursorManager::killCursorsWithMatchingSessions(
    OperationContext* opCtx, const SessionKiller::Matcher& matcher) {
    auto eraser = [&](ClusterCursorManager& mgr, CursorId id) {
        uassertStatusOK(mgr.killCursor(opCtx, id));
        LOGV2(22838, "Killing cursor as part of killing session(s)", "cursorId"_attr = id);
    };

    auto bySessionCursorKiller = makeKillCursorsBySessionAdaptor(opCtx, matcher, std::move(eraser));
    bySessionCursorKiller(*this);
    return std::make_pair(bySessionCursorKiller.getStatus(),
                          bySessionCursorKiller.getCursorsKilled());
}

stdx::unordered_set<CursorId> ClusterCursorManager::getCursorsForSession(
    LogicalSessionId lsid) const {
    std::lock_guard<std::mutex> lk(_mutex);

    stdx::unordered_set<CursorId> cursorIds;

    for (auto&& [cursorId, entry] : _cursorEntryMap) {
        if (entry.isKillPending()) {
            // Don't include sessions for killed cursors.
            continue;
        }

        auto cursorLsid = entry.getLsid();
        if (lsid == cursorLsid) {
            cursorIds.insert(cursorId);
        }
    }

    return cursorIds;
}

auto ClusterCursorManager::_getEntry(WithLock, CursorId cursorId) -> CursorEntry* {
    auto entryMapIt = _cursorEntryMap.find(cursorId);
    if (entryMapIt == _cursorEntryMap.end()) {
        return nullptr;
    }

    return &entryMapIt->second;
}

StatusWith<ClusterClientCursorGuard> ClusterCursorManager::_detachCursor(WithLock lk,
                                                                         OperationContext* opCtx,
                                                                         CursorId cursorId) {
    CursorEntry* entry = _getEntry(lk, cursorId);
    if (!entry) {
        return cursorNotFoundStatus(cursorId);
    }

    if (entry->getOperationUsingCursor()) {
        return cursorInUseStatus(cursorId, entry->getCommandUsingCursor());
    }

    // Transfer ownership away from the entry.
    ClusterClientCursorGuard cursor = entry->releaseCursor(opCtx);

    // Destroy the entry.
    size_t eraseResult = _cursorEntryMap.erase(cursorId);
    tassert(11052332, "CursorId not found in map", 1 == eraseResult);

    return std::move(cursor);
}

void setForcedCursorId(OperationContext* opCtx, CursorId cursorId) {
    change_stream::kEndOfTransactionRebuildState(opCtx).forcedCursorId = cursorId;
}

void clearForcedCursorId(OperationContext* opCtx) {
    change_stream::kEndOfTransactionRebuildState(opCtx).forcedCursorId = boost::none;
}

boost::optional<CursorId> takeForcedCursorId(OperationContext* opCtx) {
    auto& forcedCursorId = change_stream::kEndOfTransactionRebuildState(opCtx).forcedCursorId;
    if (!forcedCursorId) {
        return boost::none;
    }
    const CursorId id = *forcedCursorId;
    forcedCursorId = boost::none;
    return id;
}

}  // namespace mongo
