// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/memory_tracking/memory_usage_tracker.h"

#include "mongo/db/memory_tracking/shared_memory_budget.h"
#include "mongo/db/topology/cluster_role.h"
#include "mongo/logv2/log.h"
#include "mongo/otel/metrics/metric_names.h"
#include "mongo/otel/metrics/metric_unit.h"
#include "mongo/otel/metrics/metrics_counter.h"
#include "mongo/otel/metrics/metrics_service.h"
#include "mongo/otel/metrics/server_status_options.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/str.h"

#include <algorithm>

#include <absl/strings/string_view.h>
#include <fmt/format.h>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQuery

namespace mongo {
namespace {

absl::string_view toKey(std::string_view s) {
    return {s.data(), s.size()};
}

// Number of times a query operation was failed with an ExceededMemoryLimit error because it
// exceeded a memory-tracking limit. This is a single metric exposed on two surfaces: the
// `serverStatusOptions` below publishes it in serverStatus as
// `metrics.query.operationsFailedDueToMemoryLimit`, and the same value is exported over
// OpenTelemetry.
auto& operationsFailedDueToMemoryLimit =
    otel::metrics::MetricsService::instance().createInt64Counter(
        otel::metrics::MetricNames::kQueryOperationsFailedDueToMemoryLimit,
        "Number of query operations failed because they exceeded a memory-tracking limit",
        otel::metrics::MetricUnit::kOperations,
        {.serverStatusOptions = otel::metrics::ServerStatusOptions{
             .dottedPath = "query.operationsFailedDueToMemoryLimit", .role = ClusterRole::None}});

MONGO_COMPILER_NORETURN void memoryTrackingUnderflowFailed(int64_t diff, int64_t available);

// Intentionally out-of-line here and not inlined as a simple 'tassert()' inside 'addInternal()' for
// performance reasons. Re-inling the function into 'addInternal()' may result in a performance
// degradation on some platforms.
MONGO_COMPILER_NOINLINE void memoryTrackingUnderflowFailed(int64_t diff, int64_t available) {
    tasserted(6128100,
              fmt::format("Underflow in memory tracking, "
                          "attempting to add {} but only {} available",
                          diff,
                          available));
}

}  // namespace

SimpleMemoryUsageTracker::SimpleMemoryUsageTracker(SimpleMemoryUsageTracker* base,
                                                   MemoryUsageLimit maxAllowedMemoryUsageBytes)
    : _base(base),
      _curOpWriteChunkSize(1),
      _maxAllowedMemoryUsageBytes(std::move(maxAllowedMemoryUsageBytes)) {}

SimpleMemoryUsageTracker::SimpleMemoryUsageTracker(MemoryUsageLimit maxAllowedMemoryUsageBytes)
    : SimpleMemoryUsageTracker(nullptr, std::move(maxAllowedMemoryUsageBytes)) {}

SimpleMemoryUsageTracker::SimpleMemoryUsageTracker(SimpleMemoryUsageTracker* base,
                                                   MemoryUsageLimit maxAllowedMemoryUsageBytes,
                                                   int64_t curOpWriteChunkSize)
    : _base(base),
      _curOpWriteChunkSize(std::max<int64_t>(curOpWriteChunkSize, 1)),
      _maxAllowedMemoryUsageBytes(std::move(maxAllowedMemoryUsageBytes)) {}

void SimpleMemoryUsageTracker::setWriteToCurOp(std::function<void(int64_t, int64_t)> writeToCurOp) {
    _writeToCurOp = std::move(writeToCurOp);
}

void SimpleMemoryUsageTracker::syncToSharedIfNeeded() {
    const int64_t uniqueDelta = _inUseUniqueMemoryBytes - _lastSyncedUniqueMemoryBytes;
    if (uniqueDelta == 0 && _inUseFullMemoryBytes == _lastSyncedFullMemoryBytes) {
        return;
    }

    const int64_t syncChunkSize = _sharedBudget->syncChunkSize();
    // Small changes wait for a chunk; a return to zero is always forwarded.
    if (_inUseUniqueMemoryBytes != 0 && uniqueDelta < syncChunkSize &&
        uniqueDelta > -syncChunkSize) {
        return;
    }
    const int64_t fullDelta = _inUseFullMemoryBytes - _lastSyncedFullMemoryBytes;
    _lastSyncedFullMemoryBytes += fullDelta;
    _lastSyncedUniqueMemoryBytes += uniqueDelta;
    _sharedBudget->sync(fullDelta, uniqueDelta);
}

void SimpleMemoryUsageTracker::flushToSharedBudget() {
    const int64_t uniqueDelta = _inUseUniqueMemoryBytes - _lastSyncedUniqueMemoryBytes;
    const int64_t fullDelta = _inUseFullMemoryBytes - _lastSyncedFullMemoryBytes;
    _lastSyncedFullMemoryBytes += fullDelta;
    _lastSyncedUniqueMemoryBytes += uniqueDelta;
    _sharedBudget->sync(fullDelta, uniqueDelta, _peakTrackedMemoryBytes);
}

MemoryUsageTracker::MemoryUsageTracker(SimpleMemoryUsageTracker* baseParent,
                                       bool allowDiskUse,
                                       MemoryUsageLimit maxMemoryUsageBytes)
    : _allowDiskUse(allowDiskUse), _baseTracker(baseParent, std::move(maxMemoryUsageBytes)) {}

MemoryUsageTracker::MemoryUsageTracker(bool allowDiskUse, MemoryUsageLimit maxMemoryUsageBytes)
    : MemoryUsageTracker(nullptr, allowDiskUse, std::move(maxMemoryUsageBytes)) {}

void MemoryUsageTracker::set(std::string_view name, int64_t fullTotal, int64_t uniqueTotal) {
    (*this)[name].set(fullTotal, uniqueTotal);
}

void MemoryUsageTracker::add(std::string_view name, int64_t fullDiff, int64_t uniqueDiff) {
    (*this)[name].add(fullDiff, uniqueDiff);
}

DeduplicatorReporter::DeduplicatorReporter(std::function<void(int64_t, int64_t)> callback,
                                           int64_t serverStatusChunkSize)
    : _serverStatusChunkSize(serverStatusChunkSize), _reportCallback(std::move(callback)) {
    tassert(
        11114200, "Expected positive value for serverStatusChunkSize", _serverStatusChunkSize > 0);
}

void SimpleMemoryUsageTracker::addInternal(int64_t fullDiff, int64_t uniqueDiff) {
    // The public 'add()' only calls internal 'addInternal()' function for non-zero diffs.
    dassert(fullDiff != 0 || uniqueDiff != 0);

    _inUseFullMemoryBytes += fullDiff;
    _inUseUniqueMemoryBytes += uniqueDiff;
    if (MONGO_unlikely(_inUseFullMemoryBytes < 0 && !_sharedBudget)) {
        memoryTrackingUnderflowFailed(fullDiff, _inUseFullMemoryBytes - fullDiff);
    }
    if (MONGO_unlikely(_inUseUniqueMemoryBytes < 0 && !_sharedBudget)) {
        memoryTrackingUnderflowFailed(uniqueDiff, _inUseUniqueMemoryBytes - uniqueDiff);
    }
    // A connected tracker's figure is a signed balance, which can be far above the memory in use
    // (main +600, worker -600, main +600 reads 1200 for 600 bytes). The budget tracks the peak of
    // the real total, so the pre-connection peak is kept as it is, to be merged with the budget's
    // on disconnect.
    const int64_t figure = limitFigure();
    if (!_sharedBudget) {
        _peakTrackedMemoryBytes = std::max(_peakTrackedMemoryBytes, figure);
    }

    if (_base) {
        _base->addInternal(fullDiff, uniqueDiff);
    }

    if (_sharedBudget) {
        // The budget decides when to report to CurOp.
        syncToSharedIfNeeded();
        return;
    }

    if (!_writeToCurOp) {
        return;
    }

    // We report to CurOp only when usage crosses a chunk boundary and also whenever it returns to
    // zero -- except that until the first crossing, nothing has ever been reported, so there is
    // nothing for CurOp to be stale about, and a return to zero from that untouched state must not
    // report either. '_lastReportedLowerBound' is -1 exactly in that "never reported" state; once a
    // report has happened it is always a non-negative multiple of '_curOpWriteChunkSize'.
    if (_lastReportedLowerBound < 0) {
        if (figure < _curOpWriteChunkSize) {
            return;
        }
    } else {
        // '_curOpWriteChunkSize' is clamped to at least 1 by the constructor, so this always
        // terminates in a report -- chunk size 1 behaves exactly like "no chunking," since
        // 'offsetSinceLastReported' is then just the diff, which add() guarantees is non-zero.
        //
        // A negative offset -- usage moved below the last reported bound -- wraps to a huge
        // unsigned value, so any downward move reports immediately rather than being swallowed.
        const int64_t offsetSinceLastReported = figure - _lastReportedLowerBound;
        if (static_cast<uint64_t>(offsetSinceLastReported) <
                static_cast<uint64_t>(_curOpWriteChunkSize) &&
            figure != 0) {
            return;
        }
    }
    reportToCurOp();
    _lastReportedLowerBound =
        figure == 0 ? -1 : (figure / _curOpWriteChunkSize) * _curOpWriteChunkSize;
}

// This function is often used on the hot path of memory tracking. Don't add an unnecessary stack
// protector to save a few instructions here. The function only spills two int64_t values and passes
// their addresses to the callback function.
MONGO_COMPILER_NOINLINE MONGO_COMPILER_NO_STACK_PROTECTOR void
SimpleMemoryUsageTracker::reportToCurOp() const {
    _writeToCurOp(limitFigure(), _peakTrackedMemoryBytes);
}

void SimpleMemoryUsageTracker::resetBase(SimpleMemoryUsageTracker* base) {
    // Move our contribution, both figures, off the old base and onto the new one so the ancestor
    // chain totals stay consistent. When old and new are the same object, for example the
    // operation tracker carried across a getMore, this nets to zero.
    if (_base) {
        _base->add(-_inUseFullMemoryBytes, -_inUseUniqueMemoryBytes);
    }
    _base = base;
    if (_base) {
        _base->add(_inUseFullMemoryBytes, _inUseUniqueMemoryBytes);
    }
}

SimpleMemoryUsageTracker SimpleMemoryUsageTracker::makeFreshSimpleMemoryUsageTracker() const {
    // Copy the limit holder itself rather than a resolved byte count, so that any future
    // lazily-resolved limit stays lazy in the fresh tracker.
    SimpleMemoryUsageTracker memTracker{_base, _maxAllowedMemoryUsageBytes, _curOpWriteChunkSize};
    memTracker.setWriteToCurOp(_writeToCurOp);
    return memTracker;
}

void MemoryUsageTracker::resetCurrent() {
    for (auto& [_, funcTracker] : _functionMemoryTracker) {
        funcTracker.set(0, 0);
    }
    _baseTracker.set(0, 0);
}

void MemoryUsageTracker::clear() {
    _functionMemoryTracker.clear();
    resetCurrent();
}

SimpleMemoryUsageTracker& MemoryUsageTracker::operator[](std::string_view name) {
    auto [it, _] = _functionMemoryTracker.try_emplace(
        toKey(name), &_baseTracker, _baseTracker.maxAllowedMemoryUsageLimit());
    return it->second;
}

int64_t MemoryUsageTracker::peakTrackedMemoryBytes(std::string_view name) const {
    const auto it = _functionMemoryTracker.find(toKey(name));
    return it == _functionMemoryTracker.end() ? 0 : it->second.peakTrackedMemoryBytes();
}

void MemoryUsageTracker::assertCanSpill(std::string_view name, bool inRouter) const {
    _baseTracker.assertCanSpill(_allowDiskUse, name, inRouter);
}

MemoryUsageTracker MemoryUsageTracker::makeFreshMemoryUsageTracker() const {
    return MemoryUsageTracker(
        _baseTracker._base, allowDiskUse(), _baseTracker.maxAllowedMemoryUsageLimit());
}

void DeduplicatorReporter::add(int64_t bytesDiff, int64_t recordsDiff) {
    _inUseTrackedMemoryBytes += bytesDiff;
    _inUseRecordIdCount += recordsDiff;
    tassert(12579700,
            str::stream() << "Underflow in record count tracking, attempting to add " << recordsDiff
                          << " but only " << _inUseRecordIdCount - recordsDiff << " available",
            _inUseRecordIdCount >= 0);
    tassert(12579701,
            str::stream() << "Underflow in memory tracking, attempting to add " << bytesDiff
                          << " but only " << _inUseTrackedMemoryBytes - bytesDiff << " available",
            _inUseTrackedMemoryBytes >= 0);

    // When chunking is enabled, we report memory usage in discrete chunks (0,
    // serverStatusChunkSize, 2*serverStatusChunkSize, ...) rather than exact values.
    // This is to avoid performance regressions, but will also result having slightly less
    // accurate statistics in serverStatus.
    int64_t newLowerBound =
        (_inUseTrackedMemoryBytes / _serverStatusChunkSize) * _serverStatusChunkSize;

    // Nothing to report, early exit.
    if (newLowerBound == _lastReportedLowerBound) {
        return;
    }

    if (_reportCallback) {
        int64_t chunkedDelta = newLowerBound - _lastReportedLowerBound;
        int64_t recordIdDelta = _inUseRecordIdCount - _lastReportedRecordIdCount;
        _lastReportedLowerBound = newLowerBound;
        _lastReportedRecordIdCount = _inUseRecordIdCount;
        _reportCallback(chunkedDelta, recordIdDelta);
    }
}

namespace {
// The single place that logs, counts and throws for an exceeded memory limit, shared by the
// tracker and by consumers that track their own byte count.
[[noreturn]] void failMemoryLimitExceeded(const std::string& errmsg) {
    LOGV2_ERROR(12932700, "Query exceeded the memory limit", "error"_attr = errmsg);
    operationsFailedDueToMemoryLimit.add(1);
    uasserted(ErrorCodes::ExceededMemoryLimit, errmsg);
}
}  // namespace

void uassertedMemoryLimitExceeded(std::string_view name, int64_t used, int64_t limit) {
    failMemoryLimitExceeded(str::stream() << name << " needs too much memory. Needs: " << used
                                          << " bytes. Local memory limit: " << limit << " bytes.");
}

void SimpleMemoryUsageTracker::uassertedMemoryLimitExceeded(OperationContext* opCtx,
                                                            std::string_view name,
                                                            std::string_view stageName) const {
    str::stream msg;
    msg << name << " needs too much memory.";
    if (!stageName.empty()) {
        msg << " Stage: " << stageName << ".";
    }
    msg << " Needs: " << limitFigure()
        << " bytes. Local memory limit: " << _maxAllowedMemoryUsageBytes.get(opCtx) << " bytes.";
    int level = 1;
    for (const SimpleMemoryUsageTracker* current = _base; current; current = current->_base) {
        if (current->_base) {
            msg << " Level " << level << " memory used: " << current->inUseTrackedMemoryBytes()
                << " bytes. Level " << level
                << " memory limit: " << current->maxAllowedMemoryUsageBytes(opCtx) << " bytes.";
            ++level;
        } else {
            msg << " Global memory used: " << current->inUseTrackedMemoryBytes()
                << " bytes. Global memory limit: " << current->maxAllowedMemoryUsageBytes(opCtx)
                << " bytes.";
        }
    }
    // The shared budget's figures explain a failure of its limit.
    for (const SimpleMemoryUsageTracker* current = this; current; current = current->_base) {
        if (const auto& budget = current->_sharedBudget) {
            msg << " Memory used across all threads of the operation: "
                << budget->inUseUniqueMemoryBytes()
                << " bytes. Limit across all threads: " << budget->maxAllowedMemoryUsageBytes()
                << " bytes.";
        }
    }
    failMemoryLimitExceeded(msg);
}

void SimpleMemoryUsageTracker::assertCanSpill(bool canSpill,
                                              std::string_view name,
                                              bool inRouter) const {
    if (canSpill) {
        return;
    }

    // We are over memory limit and cannot spill; assert an error
    str::stream msg;
    msg << "Exceeded memory limit";
    if (!name.empty()) {
        msg << " for " << name;
    }
    if (inRouter) {
        msg << ", but mongos cannot spill to disk and ignores allowDiskUseByDefault; pass "
               "allowDiskUse:true to run the merge on a shard";
    } else {
        msg << ", but didn't allow external spilling; pass allowDiskUse:true to opt in";
    }

    std::string errmsg = msg;
    operationsFailedDueToMemoryLimit.add(1);
    uasserted(ErrorCodes::QueryExceededMemoryLimitNoDiskUseAllowed, errmsg);
}

}  // namespace mongo
