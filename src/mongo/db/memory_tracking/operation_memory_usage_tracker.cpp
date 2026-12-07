// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/memory_tracking/operation_memory_usage_tracker.h"

#include "mongo/db/memory_tracking/memory_usage_tracker.h"
#include "mongo/db/query/query_execution_knobs_gen.h"
#include "mongo/db/query/query_knob_descriptors_execution.h"
#include "mongo/db/query/query_knobs/query_knob_configuration.h"
#include "mongo/db/service_context.h"
#include "mongo/logv2/log.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/str.h"

#include <algorithm>
#include <limits>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQuery

namespace mongo {
namespace {

const OperationContext::Decoration<std::shared_ptr<OperationMemoryUsageTracker>> _getFromOpCtx =
    OperationContext::declareDecoration<std::shared_ptr<OperationMemoryUsageTracker>>();

}  // namespace

OperationMemoryUsageTracker::OperationMemoryUsageTracker(OperationContext* opCtx)
    // Root of every tracker base chain: the only tracker that writes to CurOp, so this is where
    // the CurOp chunk size is latched from the knob.
    : SimpleMemoryUsageTracker(nullptr,
                               MemoryUsageLimit{query_knobs::kMaxMemoryUsageBytesPerOperation},
                               internalQueryMaxWriteToCurOpMemoryUsageBytes.loadRelaxed()),
      _opCtx(opCtx) {
    setIsOperationTracker();
}

/**
 * Return the OperationMemoryUsageTracker for this operation. If we haven't yet created one, do it
 * now.
 */
OperationMemoryUsageTracker* OperationMemoryUsageTracker::getOperationMemoryUsageTracker(
    OperationContext* opCtx) {
    OperationMemoryUsageTracker* opTracker = _getFromOpCtx(opCtx).get();
    if (!opTracker) {
        auto sharedTracker = std::make_shared<OperationMemoryUsageTracker>(opCtx);
        opTracker = sharedTracker.get();
        opTracker->setWriteToCurOp(
            [opTracker](int64_t inUseTrackedMemoryBytes, int64_t peakTrackedMemBytes) {
                if (opTracker->_opCtx) {
                    CurOp::get(opTracker->_opCtx)
                        ->setMemoryTrackingStats(inUseTrackedMemoryBytes, peakTrackedMemBytes);
                } else {
                    // Being detached from an opCtx is an expected potential state - stashed
                    // tracker, or ReportToCurOp::kNo.
                    LOGV2_DEBUG(10430900,
                                5,
                                "Operation memory tracker is detached from CurOp; skipping stats "
                                "propagation");
                }
            });
        _getFromOpCtx(opCtx) = std::move(sharedTracker);
    }

    return opTracker;
}

SimpleMemoryUsageTracker OperationMemoryUsageTracker::createSimpleMemoryUsageTrackerForStage(
    const ExpressionContext& expCtx, MemoryUsageLimit maxMemoryUsageBytes) {
    return createSimpleMemoryUsageTrackerImpl(expCtx.getOperationContext(),
                                              maxMemoryUsageBytes,
                                              expCtx.getExcludeOperationMemoryTracking());
}

SimpleMemoryUsageTracker OperationMemoryUsageTracker::createSimpleMemoryUsageTrackerForSBE(
    OperationContext* opCtx, MemoryUsageLimit maxMemoryUsageBytes) {
    return createSimpleMemoryUsageTrackerImpl(opCtx, maxMemoryUsageBytes);
}

DeduplicatorReporter OperationMemoryUsageTracker::createDeduplicatorReporter(
    std::function<void(int64_t, int64_t)> callback, int64_t serverStatusChunkSize) {
    if (!feature_flags::gFeatureFlagQueryMemoryTracking.isEnabled()) {
        return DeduplicatorReporter{nullptr, serverStatusChunkSize};
    }
    return DeduplicatorReporter{std::move(callback), serverStatusChunkSize};
}

SimpleMemoryUsageTracker OperationMemoryUsageTracker::createSimpleMemoryUsageTrackerImpl(
    OperationContext* opCtx,
    MemoryUsageLimit maxMemoryUsageBytes,
    bool excludeOperationMemoryTracking) {
    if (!feature_flags::gFeatureFlagQueryMemoryTracking.isEnabled() ||
        excludeOperationMemoryTracking) {
        return SimpleMemoryUsageTracker{maxMemoryUsageBytes};
    }

    OperationMemoryUsageTracker* opTracker = getOperationMemoryUsageTracker(opCtx);
    return SimpleMemoryUsageTracker{opTracker, maxMemoryUsageBytes};
}

MemoryUsageTracker OperationMemoryUsageTracker::createMemoryUsageTrackerForStage(
    const ExpressionContext& expCtx, bool allowDiskUse, MemoryUsageLimit maxMemoryUsageBytes) {
    return createMemoryUsageTrackerImpl(expCtx, allowDiskUse, maxMemoryUsageBytes);
}

MemoryUsageTracker OperationMemoryUsageTracker::createMemoryUsageTrackerImpl(
    const ExpressionContext& expCtx, bool allowDiskUse, MemoryUsageLimit maxMemoryUsageBytes) {
    if (!feature_flags::gFeatureFlagQueryMemoryTracking.isEnabled() ||
        expCtx.getExcludeOperationMemoryTracking()) {
        return MemoryUsageTracker{allowDiskUse, maxMemoryUsageBytes};
    }

    OperationContext* opCtx = expCtx.getOperationContext();
    OperationMemoryUsageTracker* opTracker = getOperationMemoryUsageTracker(opCtx);
    return MemoryUsageTracker{opTracker, allowDiskUse, maxMemoryUsageBytes};
}

std::shared_ptr<OperationMemoryUsageTracker>
OperationMemoryUsageTracker::detachFromOpCtxIfAvailable(OperationContext* opCtx) {
    invariant(opCtx);
    auto& attached = _getFromOpCtx(opCtx);
    if (attached && attached->_sharedBudget) {
        LOGV2_DEBUG(13556113,
                    2,
                    "Stashing an operation memory tracker that is still connected to a shared "
                    "budget held by other threads",
                    "leases"_attr = attached->_sharedBudget->leases(),
                    "budgetInUseUniqueMemoryBytes"_attr =
                        attached->_sharedBudget->inUseUniqueMemoryBytes());
        // The workers can keep their leases, so the tracker stays connected to the budget.
        attached->setSharedBudgetReportTarget(nullptr);
    }
    std::shared_ptr<OperationMemoryUsageTracker> tracker = std::move(attached);
    if (tracker) {
        // The tracker outlives its opCtx while stashed on the cursor between getMores.
        tracker->_opCtx = nullptr;
    }
    return tracker;
}

void OperationMemoryUsageTracker::attachToOpCtxIfAvailable(
    OperationContext* opCtx,
    std::shared_ptr<OperationMemoryUsageTracker> tracker,
    ReportToCurOp reportToCurOp) {
    invariant(opCtx);
    if (!tracker) {
        // Nothing to publish. Leave any tracker already on the opCtx in place.
        return;
    }
    if (reportToCurOp == ReportToCurOp::kYes) {
        tracker->_opCtx = opCtx;
        if (tracker->_sharedBudget) {
            // The budget reports for all threads.
            tracker->setSharedBudgetReportTarget(opCtx);
            tracker->_sharedBudget->reportNow();
        } else {
            tracker->flushToCurOp();
        }
    } else {
        // Reset tracker _opCtx to not report to curOp.
        tracker->_opCtx = nullptr;
        if (tracker->_sharedBudget) {
            tracker->setSharedBudgetReportTarget(nullptr);
        }
    }
    _getFromOpCtx(opCtx) = std::move(tracker);
}

std::shared_ptr<OperationMemoryUsageTracker> OperationMemoryUsageTracker::getOwningIfExists(
    OperationContext* opCtx) {
    invariant(opCtx);
    return _getFromOpCtx(opCtx);
}

std::shared_ptr<OperationMemoryUsageTracker> OperationMemoryUsageTracker::getOrCreateOwning(
    OperationContext* opCtx) {
    invariant(opCtx);
    getOperationMemoryUsageTracker(opCtx);
    return _getFromOpCtx(opCtx);
}

bool OperationMemoryUsageTracker::hasTrackerOnOpCtx(OperationContext* opCtx) {
    return _getFromOpCtx(opCtx) != nullptr;
}

OperationMemoryUsageTracker* OperationMemoryUsageTracker::getIfExists(OperationContext* opCtx) {
    return _getFromOpCtx(opCtx).get();
}

void OperationMemoryUsageTracker::rebindToOperation(SimpleMemoryUsageTracker& tracker,
                                                    const ExpressionContext& expCtx,
                                                    OperationContext* opCtx) {
    if (!feature_flags::gFeatureFlagQueryMemoryTracking.isEnabled() ||
        expCtx.getExcludeOperationMemoryTracking()) {
        return;
    }
    tracker.resetBase(getOperationMemoryUsageTracker(opCtx));
}

std::shared_ptr<SharedMemoryBudget> OperationMemoryUsageTracker::getOrCreateSharedBudget(
    OperationContext* opCtx) {
    if (!_sharedBudget) {
        // connectToSharedBudget syncs the local memory usage to the shared budget. However, since
        // it does not have a reporter yet, nothing is reported to CurOp until reportNow() has been
        // called.
        connectToSharedBudget(
            opCtx,
            SharedMemoryBudget::create(
                maxAllowedMemoryUsageBytes(opCtx),
                curOpWriteChunkSize(),
                QueryKnobConfiguration::get(opCtx).getMemoryUsageSharedBudgetSyncChunkBytes()));

        // SharedBudget continues reporting through the same OperationContext the
        // OperationMemoryUsageTracker reports to.
        setSharedBudgetReportTarget(_opCtx);
        _sharedBudget->reportNow();
    }
    return _sharedBudget;
}

void OperationMemoryUsageTracker::setSharedBudgetReportTarget(OperationContext* opCtx) {
    // The CurOp is looked up here because the main thread owns the opCtx's CurOp stack.
    if (!opCtx) {
        _sharedBudget->setReporter(nullptr);
        return;
    }
    _sharedBudget->setReporter([curOp = CurOp::get(opCtx)](int64_t inUseUniqueMemoryBytes,
                                                           int64_t peakTrackedMemoryBytes) {
        curOp->setMemoryTrackingStats(inUseUniqueMemoryBytes, peakTrackedMemoryBytes);
    });
}

void OperationMemoryUsageTracker::connectToSharedBudget(
    OperationContext* opCtx, std::shared_ptr<SharedMemoryBudget> budget) {
    tassert(13556104, "connecting a tracker that is already connected", !_sharedBudget);
    _sharedBudget = std::move(budget);

    // A worker's opCtx does not carry the query's settings, so use the budget's limit.
    setMaxAllowedMemoryUsage(MemoryUsageLimit{_sharedBudget->maxAllowedMemoryUsageBytes()});

    // Send what this tracker already holds.
    flushToSharedBudget();
}

void OperationMemoryUsageTracker::disconnectFromSharedBudget() {
    tassert(13556101, "disconnecting a tracker that is not connected", _sharedBudget);

    // The workers flushed their figures when released, so the budget holds the operation's total.
    flushToSharedBudget();
    tassert(13556106,
            str::stream() << "shared memory budget is below zero after every other thread was "
                          << "drained: " << _sharedBudget->inUseUniqueMemoryBytes() << " bytes, "
                          << _sharedBudget->inUseFullMemoryBytes() << " full bytes",
            _sharedBudget->inUseUniqueMemoryBytes() >= 0 &&
                _sharedBudget->inUseFullMemoryBytes() >= 0);

    disconnectUnchecked();
}

bool OperationMemoryUsageTracker::tryDisconnectFromSharedBudget() {
    if (!_sharedBudget) {
        LOGV2_ERROR(13556110, "Disconnecting a tracker that is not connected to a shared budget");
        return false;
    }
    flushToSharedBudget();
    const bool consistent =
        _sharedBudget->inUseUniqueMemoryBytes() >= 0 && _sharedBudget->inUseFullMemoryBytes() >= 0;
    if (!consistent) {
        LOGV2_ERROR(13556111,
                    "Shared memory budget is below zero after every other thread was drained",
                    "budgetInUseUniqueMemoryBytes"_attr = _sharedBudget->inUseUniqueMemoryBytes(),
                    "budgetInUseFullMemoryBytes"_attr = _sharedBudget->inUseFullMemoryBytes());
    }
    // Disconnect even when inconsistent, so the operation does not stay on the shared budget.
    disconnectUnchecked();
    return consistent;
}

void OperationMemoryUsageTracker::disconnectWorker() {
    if (!_sharedBudget) {
        return;
    }
    // The budget keeps this tracker's figures; the main tracker takes them over when the last
    // lease ends.
    flushToSharedBudget();
    _sharedBudget.reset();
    _lastSyncedUniqueMemoryBytes = 0;
    _lastSyncedFullMemoryBytes = 0;
}

void OperationMemoryUsageTracker::disconnectUnchecked() {
    // Only the main tracker disconnects.
    _sharedBudget->setReporter(nullptr);

    raisePeakTo(_sharedBudget->peakTrackedMemoryBytes());

    // Take over the operation's figures, which are in the budget. Clamped at zero.
    adoptFigures(std::max<int64_t>(_sharedBudget->inUseFullMemoryBytes(), 0),
                 std::max<int64_t>(_sharedBudget->inUseUniqueMemoryBytes(), 0));
    _sharedBudget.reset();
    _lastSyncedUniqueMemoryBytes = 0;
    _lastSyncedFullMemoryBytes = 0;

    // The peak may have risen without a chunk crossing.
    flushToCurOp();
}

}  // namespace mongo
