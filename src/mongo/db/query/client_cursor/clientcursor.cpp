// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/client_cursor/clientcursor.h"

#include "mongo/db/change_stream_metrics_util.h"
#include "mongo/db/client.h"
#include "mongo/db/commands/server_status/server_status_metric.h"
#include "mongo/db/curop.h"
#include "mongo/db/memory_tracking/operation_memory_usage_tracker.h"
#include "mongo/db/memory_tracking/query_memory_load_shedding.h"
#include "mongo/db/query/client_cursor/cursor_manager.h"
#include "mongo/db/query/client_cursor/cursor_server_params.h"
#include "mongo/db/query/client_cursor/generic_cursor_utils.h"
#include "mongo/db/query/plan_explainer.h"
#include "mongo/db/query/query_latency_accumulator.h"
#include "mongo/db/query/query_lifespan.h"
#include "mongo/db/query/query_stats/q_error_histogram_sink.h"
#include "mongo/db/query/query_stats/query_stats.h"
#include "mongo/db/query/query_stats/supplemental_metrics_stats.h"
#include "mongo/db/shard_role/shard_catalog/external_data_source_scope_guard.h"
#include "mongo/db/shard_role/shard_catalog/raw_data_operation.h"
#include "mongo/db/storage/write_unit_of_work.h"
#include "mongo/util/background.h"
#include "mongo/util/clock_source.h"
#include "mongo/util/concurrency/idle_thread_block.h"
#include "mongo/util/exit.h"

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include <boost/cstdint.hpp>
#include <boost/optional/optional.hpp>
#include <fmt/format.h>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kCommand

namespace mongo {
using namespace std::literals::string_view_literals;
namespace {

auto& gCursorStats = *new CursorStats{};

namespace change_stream_metrics {

// The total number of change stream cursors opened since the start of the mongoD process. This
// counter corresponds to the OTEL metric "serverStatus.metrics.changeStreams.cursor.totalOpened".
auto& gCursorsTotalOpened = change_stream::createCurorsTotalOpened();

// The OTEL metric "serverStatus.metrics.changeStreams.cursor.lifespan" in the mongoD process.
auto& gLifespan = change_stream::createCursorsLifespan();

// The OTEL metric "serverStatus.metrics.changeStreams.cursor.open.total" for the currently open
// cursors in the mongoD process.
auto& gCursorsOpenTotal = change_stream::createCursorsOpenTotal();

// The OTEL metric "serverStatus.metrics.changeStreams.cursor.open.pinned" for the currently active
// cursors in the mongoD process.
auto& gCursorsOpenPinned = change_stream::createCursorsOpenPinned();

// Error counters — registered at startup so they appear in serverStatus before any errors occur.
auto& gErrorNonRetriableHistoryLost = change_stream::errorNonRetriableHistoryLost();
auto& gErrorNonRetriableFatalError = change_stream::errorNonRetriableFatalError();
auto& gErrorNonRetriableBsonObjectTooLarge = change_stream::errorNonRetriableBsonObjectTooLarge();
auto& gErrorNonRetriableEndOfTransactionEvicted =
    change_stream::errorNonRetriableEndOfTransactionEvicted();
auto& gErrorNonRetriableOther = change_stream::errorNonRetriableOther();
auto& gErrorRetriableInterruptedDueToReplStateChange =
    change_stream::errorRetriableInterruptedDueToReplStateChange();
auto& gErrorRetriableRetryChangeStream = change_stream::errorRetriableRetryChangeStream();
auto& gErrorRetriableOther = change_stream::errorRetriableOther();

// Throughput metrics
auto& gCursorDocsReturned = change_stream::cursorDocsReturned();
auto& gCursorBytesReturned = change_stream::cursorBytesReturned();
auto& gCursorBatchesReturned = change_stream::cursorBatchesReturned();
auto& gCursorDocsExamined = change_stream::cursorDocsExamined();
auto& gCursorBytesRead = change_stream::cursorBytesRead();

}  // namespace change_stream_metrics
}  // namespace

Counter64& CursorStats::_makeStat(std::string_view name) {
    static constexpr auto prefix = "cursor"sv;
    return *MetricBuilder<Counter64>(fmt::format("{}.{}", prefix, name))
                .setRole(ClusterRole::ShardServer);
}

CursorStats& cursorStats() {
    return gCursorStats;
}

void incrementCursorLifespanMetric(Date_t birth, Date_t death) {
    if (MONGO_unlikely(birth > death)) {
        // This can happen because the ClockSource values used for calculating dates are not
        // guaranteed to be monotonic.
        birth = death;
    }
    auto elapsed = death - birth;
    if (elapsed < Seconds(1)) {
        cursorStats().lifespanLessThan1Second.increment();
    } else if (elapsed < Seconds(5)) {
        cursorStats().lifespanLessThan5Seconds.increment();
    } else if (elapsed < Seconds(15)) {
        cursorStats().lifespanLessThan15Seconds.increment();
    } else if (elapsed < Seconds(30)) {
        cursorStats().lifespanLessThan30Seconds.increment();
    } else if (elapsed < Minutes(1)) {
        cursorStats().lifespanLessThan1Minute.increment();
    } else if (elapsed < Minutes(10)) {
        cursorStats().lifespanLessThan10Minutes.increment();
    } else {
        cursorStats().lifespanGreaterThanOrEqual10Minutes.increment();
    }
}

const ClientCursor::Decoration<std::shared_ptr<ExternalDataSourceScopeGuard>>
    ExternalDataSourceScopeGuard::get =
        ClientCursor::declareDecoration<std::shared_ptr<ExternalDataSourceScopeGuard>>();

ClientCursor::ClientCursor(ClientCursorParams params,
                           CursorId cursorId,
                           OperationContext* operationUsingCursor,
                           Date_t now)
    : _cursorid(cursorId),
      _nss(std::move(params.nss)),
      _authenticatedUser(std::move(params.authenticatedUser)),
      _lsid(operationUsingCursor->getLogicalSessionId()),
      // Retryable writes will have a txnNumber we do not want to associate with the cursor. We only
      // want to set this field for transactions.
      _txnNumber(operationUsingCursor->inMultiDocumentTransaction()
                     ? operationUsingCursor->getTxnNumber()
                     : boost::none),
      _apiParameters(std::move(params.apiParameters)),
      _writeConcernOptions(std::move(params.writeConcernOptions)),
      _readConcernArgs(std::move(params.readConcernArgs)),
      _readPreferenceSetting(std::move(params.readPreferenceSetting)),
      _rawData(isRawDataOperation(operationUsingCursor)),
      _originatingCommand(generic_cursor::maybeRedactOriginatingCommand(
          params.originatingCommandObj,
          CurOp::get(operationUsingCursor)->getShouldOmitDiagnosticInformation())),
      _originatingPrivileges(std::move(params.originatingPrivileges)),
      _tailableMode(params.tailableMode),
      _isNoTimeout(params.isNoTimeout),
      _exec(std::move(params.exec)),
      _operationUsingCursor(operationUsingCursor),
      _lastUseDate(now),
      _createdDate(now),
      _planSummary(_exec->getPlanExplainer().getPlanSummary()),
      _planCacheKey(CurOp::get(operationUsingCursor)->debug().planCacheKey),
      _planCacheShapeHash(CurOp::get(operationUsingCursor)->debug().planCacheShapeHash),
      _queryShapeHash(CurOp::get(operationUsingCursor)->debug().getQueryShapeHash()),
      _querySettings(CurOp::get(operationUsingCursor)->debug().getQuerySettings()),
      _queryStatsKeyHash(CurOp::get(operationUsingCursor)->debug().getQueryStatsInfo().keyHash),
      _queryStatsKey(std::move(CurOp::get(operationUsingCursor)->debug().getQueryStatsInfo().key)),
      _isChangeStreamQuery(CurOp::get(operationUsingCursor)->debug().isChangeStreamQuery),
      _usesOptimizedUpdateLookup(
          CurOp::get(operationUsingCursor)->debug().usesOptimizedUpdateLookup),
      _requiresEndOfTransaction(CurOp::get(operationUsingCursor)->debug().requiresEndOfTransaction),
      _shouldOmitDiagnosticInformation(
          CurOp::get(operationUsingCursor)->getShouldOmitDiagnosticInformation()),
      _opKey(operationUsingCursor->getOperationKey()),
      _mayHoldMongotTaskExecutor(params.mayHoldMongotTaskExecutor),
      _reportsCursorStageReturned(params.reportsCursorStageReturned),
      // Take a co-owning reference to the operation's memory tracker.
      _memoryUsageTracker(OperationMemoryUsageTracker::getOwningIfExists(operationUsingCursor)) {
    invariant(_exec);
    invariant(_operationUsingCursor);

    _queryLifespan = QueryLifespan::get(operationUsingCursor).handle();
    // Count only cursors the client's own command opened. A DBDirectClient sub-query reuses the
    // parent's OperationContext and so its lifespan, but it is not a sibling competing to
    // publish: it never holds a query-stats key, and it is consumed within the parent's
    // execution rather than outliving it.
    if (!operationUsingCursor->getClient()->isInDirectClient()) {
        query_stats::QErrorHistogramSink::get(*_queryLifespan).onCursorRegistered();
    }

    // Exclude tailable and change-stream cursors from queryLatencies since they can stay open
    // indefinitely.
    if (_tailableMode != TailableModeEnum::kNormal) {
        QueryLatencyAccumulator::get(operationUsingCursor).exclude();
    }

    cursorStats().open.increment();
    cursorStats().totalOpened.increment();

    if (_isChangeStreamQuery) {
        change_stream_metrics::gCursorsTotalOpened.add(1);
        change_stream_metrics::gCursorsOpenTotal.add(1);
    }

    if (isNoTimeout()) {
        // cursors normally timeout after an inactivity period to prevent excess memory use
        // setting this prevents timeout of the cursor in question.
        cursorStats().openNoTimeout.increment();
    }
}

ClientCursor::~ClientCursor() {
    // Cursors must be unpinned and deregistered from their cursor manager before being deleted.
    invariant(!_operationUsingCursor);
    invariant(_disposed);

    // We manually dispose of the PlanExecutor here to release all acquisitions. This must be
    // deleted before the yielded acquisitions since the execution plan may maintain pointers to the
    // TransactionResources.
    _exec.reset();
    // If we are holding transaction resources we must dispose of them before destroying the object.
    // Not doing so is a programming failure.
    _transactionResources.dispose();
}

void ClientCursor::dispose(OperationContext* opCtx, boost::optional<Date_t> now) {
    if (_disposed) {
        return;
    }

    try {
        updateMetricsOnDispose(now);
    } catch (...) {
        // If any exception occurs when updating metrics, ignore it and continue the disposal.
    }

    _exec->dispose(opCtx);
    // Update opCtx of the decorated ExternalDataSourceScopeGuard object so that it can drop virtual
    // collections in the new 'opCtx'.
    ExternalDataSourceScopeGuard::updateOperationContext(this, opCtx);
    _disposed = true;


    // Read the q-error histograms from the lifespan this cursor retains, not from 'opCtx':
    // disposal can run under an unrelated operation (killCursors, the cursor reaper, shutdown)
    // or with no operation context at all, and the data belongs to the query this cursor served.
    // The read is a non-destructive snapshot, so a sibling cursor sharing the lifespan - two
    // cursors of one $search operation, say - sees exactly the same data rather than whatever
    // the first one to be disposed left behind.
    query_stats::writeQueryStatsOnCursorDisposeOrKill(
        opCtx,
        _queryStatsKeyHash,
        std::move(_queryStatsKey),
        _isChangeStreamQuery,
        _firstResponseExecutionTime,
        _metrics,
        _queryStatsErrorCode,
        takeSupplementalMetrics(),
        query_stats::qErrorHistogramSnapshot(_queryLifespan));
}

GenericCursor ClientCursor::toGenericCursor() const {
    GenericCursor gc;
    gc.setCursorId(cursorid());
    gc.setNs(nss());
    gc.setNDocsReturned(_metrics.nreturned.value_or(0));
    gc.setTailable(isTailable());
    gc.setAwaitData(isAwaitData());
    gc.setNoCursorTimeout(isNoTimeout());
    if (_shouldOmitDiagnosticInformation && !_originatingCommand.isEmpty()) {
        gc.setRedacted(true);
    }
    gc.setOriginatingCommand(getOriginatingCommandObj());
    gc.setLsid(getSessionId());
    gc.setTxnNumber(_txnNumber);
    gc.setLastAccessDate(getLastUseDate());
    gc.setCreatedDate(getCreatedDate());
    gc.setNBatchesReturned(getNBatches());
    if (_memoryUsageTracker) {
        if (auto inUseTrackedMemBytes = _memoryUsageTracker->inUseTrackedMemoryBytes()) {
            gc.setInUseTrackedMemBytes(inUseTrackedMemBytes);
        }
        if (auto peakTrackedMemBytes = _memoryUsageTracker->peakTrackedMemoryBytes()) {
            gc.setPeakTrackedMemBytes(peakTrackedMemBytes);
        }
    }
    gc.setPlanSummary(getPlanSummary());
    if (auto opCtx = _operationUsingCursor) {
        gc.setOperationUsingCursorId(opCtx->getOpID());
    }
    if (isChangeStreamQuery()) {
        gc.setChangeStreams(_changeStreamMetrics);
    }
    gc.setLastKnownCommittedOpTime(_lastKnownCommittedOpTime);
    return gc;
}

void ClientCursor::updateMetricsOnDispose(boost::optional<Date_t> now) {
    // Should only be called once per cursor.
    dassert(!_disposed);

    if (now) {
        incrementCursorLifespanMetric(_createdDate, *now);

        if (_isChangeStreamQuery) {
            // Clamp to values >= 0, because clock values may go backwards.
            const int64_t lifespanUs = std::max<int64_t>(0, (*now - _createdDate).count() * 1000);
            change_stream_metrics::gLifespan.record(lifespanUs);
        }
    }

    cursorStats().open.decrement();
    if (_isChangeStreamQuery) {
        change_stream_metrics::gCursorsOpenTotal.add(-1);
    }
    if (isNoTimeout()) {
        cursorStats().openNoTimeout.decrement();
    }

    if (_metrics.nBatches && *_metrics.nBatches > 1) {
        cursorStats().moreThanOneBatch.increment();
    }
}

void ClientCursor::updateMetricsOnUnpin(const ChangeStreamCursorMetrics& csMetrics) {
    if (_isChangeStreamQuery) {
        _changeStreamMetrics = csMetrics;
    }
}

void ClientCursor::captureSupplementalMetricsIfNeeded(const OpDebug& opDebug) {
    if (_supplementalMetrics) {
        return;
    }
    _supplementalMetrics = query_stats::computeSupplementalQueryStatsMetrics(opDebug);
}

std::vector<std::unique_ptr<query_stats::SupplementalStatsEntry>>
ClientCursor::takeSupplementalMetrics() {
    // We intentionally leave _supplementalMetrics engaged after the move rather than resetting it
    // to boost::none so that its has_value() is the once-guard that prevents
    // captureSupplementalMetricsIfNeeded from re-capturing on getMores, whose OpDebug has no
    // planning data.
    if (!_supplementalMetrics) {
        return {};
    }
    return std::move(*_supplementalMetrics);
}

//
// Pin methods
//

ClientCursorPin::ClientCursorPin(OperationContext* opCtx,
                                 ClientCursor* cursor,
                                 CursorManager* cursorManager)
    : _opCtx(opCtx),
      _cursor(cursor),
      _cursorManager(cursorManager),
      _interruptibleLockGuard(std::make_unique<InterruptibleLockGuard>(opCtx)) {
    invariant(_cursor);
    invariant(_cursor->_operationUsingCursor);
    invariant(!_cursor->_disposed);
    // We keep track of the number of cursors currently pinned. The cursor can become unpinned
    // either by being released back to the cursor manager or by being deleted. A cursor may be
    // transferred to another pin object via move construction or move assignment, but in this case
    // it is still considered pinned.
    cursorStats().openPinned.increment();
    if (_cursor->_isChangeStreamQuery) {
        change_stream_metrics::gCursorsOpenPinned.add(1);
    }
    // Publish a copy of the tracker onto the operation context.
    OperationMemoryUsageTracker::attachToOpCtxIfAvailable(opCtx, _cursor->_memoryUsageTracker);
}

ClientCursorPin::ClientCursorPin(ClientCursorPin&& other)
    : _opCtx(other._opCtx),
      _cursor(other._cursor),
      _cursorManager(other._cursorManager),
      _interruptibleLockGuard(std::move(other._interruptibleLockGuard)) {
    // The pinned cursor is being transferred to us from another pin. The 'other' pin must have a
    // pinned cursor.
    invariant(other._cursor);
    invariant(other._cursor->_operationUsingCursor);

    // Be sure to set the 'other' pin's cursor to null in order to transfer ownership to ourself.
    other._cursor = nullptr;
    other._opCtx = nullptr;
    other._cursorManager = nullptr;
}

ClientCursorPin& ClientCursorPin::operator=(ClientCursorPin&& other) {
    if (this == &other) {
        return *this;
    }

    // The pinned cursor is being transferred to us from another pin. The 'other' pin must have a
    // pinned cursor, and we must not have a cursor.
    invariant(!_cursor);
    invariant(other._cursor);
    invariant(other._cursor->_operationUsingCursor);

    // Copy the cursor pointer to ourselves, but also be sure to set the 'other' pin's cursor to
    // null so that it no longer has the cursor pinned.
    // Be sure to set the 'other' pin's cursor to null in order to transfer ownership to ourself.
    _cursor = other._cursor;
    other._cursor = nullptr;

    _opCtx = other._opCtx;
    other._opCtx = nullptr;

    _cursorManager = other._cursorManager;
    other._cursorManager = nullptr;

    _interruptibleLockGuard = std::move(other._interruptibleLockGuard);

    return *this;
}

ClientCursorPin::~ClientCursorPin() {
    release();
}

void ClientCursorPin::release() {
    if (!_cursor) {
        return;
    }

    invariant(_cursor->_operationUsingCursor);
    invariant(_cursorManager);

    // Reclaim the tracker from the operation context, but only overwrite the cursor's reference if
    // one was there -- otherwise keep the reference captured at construction (don't clobber it).
    if (auto tracker = OperationMemoryUsageTracker::detachFromOpCtxIfAvailable(
            _cursor->_operationUsingCursor)) {
        _cursor->_memoryUsageTracker = std::move(tracker);
    }
    const bool isChangeStream = _cursor->_isChangeStreamQuery;

    // Unpin the cursor. This must be done by calling into the cursor manager, since the cursor
    // manager must acquire the appropriate mutex in order to safely perform the unpin operation.
    _cursorManager->unpin(_opCtx, std::unique_ptr<ClientCursor, ClientCursor::Deleter>(_cursor));
    cursorStats().openPinned.decrement();
    if (isChangeStream) {
        change_stream_metrics::gCursorsOpenPinned.add(-1);
    }

    _cursor = nullptr;
}

void ClientCursorPin::deleteUnderlying() {
    invariant(_cursor);
    invariant(_cursor->_operationUsingCursor);
    invariant(_cursorManager);

    const bool isChangeStreamQuery = _cursor->_isChangeStreamQuery;
    std::unique_ptr<ClientCursor, ClientCursor::Deleter> ownedCursor(_cursor);
    _cursor = nullptr;
    _cursorManager->deregisterAndDestroyCursor(_opCtx, std::move(ownedCursor));

    cursorStats().openPinned.decrement();
    if (isChangeStreamQuery) {
        change_stream_metrics::gCursorsOpenPinned.add(-1);
    }
}

ClientCursor* ClientCursorPin::getCursor() const {
    return _cursor;
}

namespace {
//
// ClientCursorMonitor
//

/**
 * Thread for timing out inactive cursors.
 */
class ClientCursorMonitor : public BackgroundJob {
public:
    std::string name() const override {
        return "ClientCursorMonitor";
    }

    void run() override {
        ThreadClient tc("clientcursormon", getGlobalServiceContext()->getService());

        // The timeout and idle-cursor shedding sweeps have independent intervals. Each pass runs
        // whichever sweeps are due, then sleeps until the next one is.
        Date_t lastTimeoutSweep;
        Date_t lastSheddingSweep;
        while (!globalInShutdownDeprecated()) {
            const Milliseconds timeoutInterval = Seconds(getClientCursorMonitorFrequencySecs());
            const boost::optional<Milliseconds> shedInterval =
                queryMemoryIdleQuerySheddingInterval();
            Date_t now;
            Date_t afterSweeps;
            {
                const ServiceContext::UniqueOperationContext opCtx = cc().makeOperationContext();
                now = opCtx->getServiceContext()->getPreciseClockSource()->now();
                auto* cursorManager = CursorManager::get(opCtx.get());
                if (now - lastTimeoutSweep >= timeoutInterval) {
                    lastTimeoutSweep = now;
                    try {
                        cursorStats().timedOut.increment(
                            cursorManager->timeoutCursors(opCtx.get(), now));
                    } catch (const DBException& e) {
                        LOGV2_WARNING(
                            7466202,
                            "Cursor Time Out job encountered unexpected error, will retry after "
                            "cursor time out interval",
                            "error"_attr = e.toString());
                    }
                    cursorManager->expireReapedCursorReasons(now);
                }
                if (shedInterval && now - lastSheddingSweep >= *shedInterval) {
                    lastSheddingSweep = now;
                    try {
                        cursorStats().shedForMemory.increment(
                            cursorManager->shedCursorsForMemoryPressure(opCtx.get()));
                    } catch (const DBException& e) {
                        LOGV2_WARNING(13200202,
                                      "Idle-cursor query-memory load shedding encountered "
                                      "unexpected error, will retry after cursor monitor interval",
                                      "error"_attr = e.toString());
                    }
                }
                // Measure the remaining wait from after the sweeps, which may have taken a while.
                afterSweeps = opCtx->getServiceContext()->getPreciseClockSource()->now();
            }
            Date_t nextSweep = lastTimeoutSweep + timeoutInterval;
            if (shedInterval) {
                nextSweep = std::min(nextSweep, lastSheddingSweep + *shedInterval);
            }
            MONGO_IDLE_THREAD_BLOCK;
            sleepmillis(
                std::max<long long>(1, durationCount<Milliseconds>(nextSweep - afterSweeps)));
        }
    }
};

auto getClientCursorMonitor = ServiceContext::declareDecoration<ClientCursorMonitor>();
}  // namespace

void startClientCursorMonitor() {
    getClientCursorMonitor(getGlobalServiceContext()).go();
}

}  // namespace mongo
