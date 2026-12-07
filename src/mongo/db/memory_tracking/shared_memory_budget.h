// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/platform/atomic.h"
#include "mongo/util/modules.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <new>

namespace mongo {

/**
 * Memory accounting shared by the threads of one operation, where the per-operation limit is
 * enforced across them. Threads add their changes in chunks, so the total can lag by about a chunk
 * per thread. It also decides when the operation's figures are written to the main CurOp.
 *
 * There is one budget per operation, kept on the main operation tracker. It counts the workers
 * leased against it: the last release means the operation is back on one thread.
 */
class [[MONGO_MOD_PUBLIC]] SharedMemoryBudget {
public:
    SharedMemoryBudget(const SharedMemoryBudget&) = delete;
    SharedMemoryBudget& operator=(const SharedMemoryBudget&) = delete;

    /**
     * 'curOpWriteChunkSize' is the granularity of the CurOp reports; values below 1 mean 1.
     */
    static std::shared_ptr<SharedMemoryBudget> create(int64_t maxAllowedMemoryUsageBytes,
                                                      int64_t curOpWriteChunkSize = 1,
                                                      int64_t syncChunkSize = 1) {
        return std::shared_ptr<SharedMemoryBudget>(
            new SharedMemoryBudget(maxAllowedMemoryUsageBytes, curOpWriteChunkSize, syncChunkSize));
    }

    /**
     * Adds a thread's change since its last sync to the totals. The limit applies to the unique
     * total. Never throws.
     */
    void sync(int64_t fullDiff, int64_t uniqueDiff) {
        if (fullDiff != 0) {
            _inUseFullMemoryBytes.fetchAndAddRelaxed(fullDiff);
        }
        if (uniqueDiff == 0) {
            return;
        }
        const int64_t total = _inUseUniqueMemoryBytes.fetchAndAddRelaxed(uniqueDiff) + uniqueDiff;
        raisePeakTo(total);
        reportIfCrossedChunk(total);
    }

    /**
     * Like sync(), and also raises the peak to 'trackerPeak', the highest figure the syncing
     * tracker has seen. For a tracker's flush, not the per-change path: the peak is raised first,
     * so it is kept even when the diffs are zero. Never throws.
     */
    void sync(int64_t fullDiff, int64_t uniqueDiff, int64_t trackerPeak) {
        raisePeakTo(trackerPeak);
        sync(fullDiff, uniqueDiff);
    }

    /**
     * For a change that moves both figures equally.
     */
    void sync(int64_t diff) {
        sync(diff, diff);
    }

    /**
     * Counts a worker leased against this budget.
     */
    void addLease() {
        _leases.fetchAndAdd(1);
    }

    /**
     * The number of workers currently leased.
     */
    int32_t leases() const {
        return _leases.load();
    }

    /**
     * Ends a lease and returns how many are left: zero means the operation is back on one thread,
     * negative means there was none to end. Never throws.
     */
    int32_t releaseLease() {
        return _leases.fetchAndAdd(-1) - 1;
    }

    /**
     * True if the total of all threads is within the limit.
     */
    bool withinMemoryLimit() const {
        return inUseUniqueMemoryBytes() <= _maxAllowedMemoryUsageBytes;
    }

    /**
     * Bytes left before the total exceeds the limit; negative if it is over.
     */
    int64_t remainingMemoryUsageBytes() const {
        return _maxAllowedMemoryUsageBytes - inUseUniqueMemoryBytes();
    }

    /**
     * Receives the operation's total in use (never negative) and its peak.
     */
    using Reporter =
        std::function<void(int64_t inUseUniqueMemoryBytes, int64_t peakTrackedMemoryBytes)>;

    /**
     * Sets, or with an empty function removes, the reporter.
     */
    void setReporter(Reporter reporter) {
        std::lock_guard lk(_reportMutex);
        _reporter = std::move(reporter);
        _hasReporter.storeRelaxed(static_cast<bool>(_reporter));
    }

    /**
     * Sends the current figures to the reporter, if any.
     */
    void report() const {
        std::lock_guard lk(_reportMutex);
        if (_reporter) {
            // In-use is read first, so the peak is never below it.
            const int64_t inUse = std::max<int64_t>(inUseUniqueMemoryBytes(), 0);
            _reporter(inUse, std::max<int64_t>(peakTrackedMemoryBytes(), inUse));
        }
    }

    /**
     * Like report(), whatever the chunk. For when a new CurOp starts to show the operation.
     */
    void reportNow() {
        std::lock_guard lk(_reportMutex);
        if (!_reporter) {
            return;
        }
        const int64_t inUse = std::max<int64_t>(inUseUniqueMemoryBytes(), 0);
        _lastReportedLowerBound.storeRelaxed(lowerBoundOf(inUse));
        _reporter(inUse, std::max<int64_t>(peakTrackedMemoryBytes(), inUse));
    }

    int64_t inUseUniqueMemoryBytes() const {
        return _inUseUniqueMemoryBytes.loadRelaxed();
    }

    /**
     * The total of the threads' full figures. Not limited.
     */
    int64_t inUseFullMemoryBytes() const {
        return _inUseFullMemoryBytes.loadRelaxed();
    }

    /**
     * The highest total seen at a sync point.
     */
    int64_t peakTrackedMemoryBytes() const {
        return _peakTrackedMemoryBytes.loadRelaxed();
    }

    int64_t maxAllowedMemoryUsageBytes() const {
        return _maxAllowedMemoryUsageBytes;
    }

    int64_t syncChunkSize() const {
        return _syncChunkSize;
    }

private:
    SharedMemoryBudget(int64_t maxAllowedMemoryUsageBytes,
                       int64_t curOpWriteChunkSize,
                       int64_t syncChunkSize)
        : _maxAllowedMemoryUsageBytes(maxAllowedMemoryUsageBytes),
          _curOpWriteChunkSize(std::max<int64_t>(curOpWriteChunkSize, 1)),
          _syncChunkSize(std::max<int64_t>(syncChunkSize, 1)) {}

    // Raises the peak to 'figure' if that is higher; the CAS runs only when it is.
    void raisePeakTo(int64_t figure) {
        int64_t observed = _peakTrackedMemoryBytes.loadRelaxed();
        while (figure > observed && !_peakTrackedMemoryBytes.compareAndSwap(&observed, figure)) {
        }
    }

    // The chunk boundary left by a report at 'figure': -1 for zero.
    int64_t lowerBoundOf(int64_t figure) const {
        return figure == 0 ? -1 : (figure / _curOpWriteChunkSize) * _curOpWriteChunkSize;
    }

    /**
     * Reports 'total' if it is a chunk away from the last report, below it, or zero. The thread
     * that moves the boundary reports.
     */
    void reportIfCrossedChunk(int64_t total) {
        // The boundary is left alone so the next reporter starts with reportNow().
        if (!_hasReporter.loadRelaxed()) {
            return;
        }
        // Transiently negative when a release syncs before its charge.
        const int64_t figure = std::max<int64_t>(total, 0);
        int64_t lower = _lastReportedLowerBound.loadRelaxed();
        while (true) {
            if (lower < 0) {
                if (figure < _curOpWriteChunkSize) {
                    return;
                }
            } else if (static_cast<uint64_t>(figure - lower) <
                           static_cast<uint64_t>(_curOpWriteChunkSize) &&
                       figure != 0) {
                // Below the boundary the difference wraps, so any move down is reported.
                return;
            }
            if (_lastReportedLowerBound.compareAndSwap(&lower, lowerBoundOf(figure))) {
                break;
            }
        }
        report();
    }

    const int64_t _maxAllowedMemoryUsageBytes;
    const int64_t _curOpWriteChunkSize;
    const int64_t _syncChunkSize;

    // Each on its own cache line, to avoid false sharing between threads.
    alignas(std::hardware_destructive_interference_size) Atomic<int64_t> _inUseUniqueMemoryBytes{0};
    alignas(std::hardware_destructive_interference_size) Atomic<int64_t> _peakTrackedMemoryBytes{0};
    alignas(std::hardware_destructive_interference_size) Atomic<int64_t> _inUseFullMemoryBytes{0};

    // Read at every sync, written when a report is due.
    alignas(std::hardware_destructive_interference_size) Atomic<int64_t> _lastReportedLowerBound{
        -1};

    // Lets a sync skip the mutex when there is no reporter.
    Atomic<bool> _hasReporter{false};

    // Changes only when a worker is leased or returned.
    Atomic<int32_t> _leases{0};

    // Serializes reports.
    mutable std::mutex _reportMutex;
    Reporter _reporter;
};

}  // namespace mongo
