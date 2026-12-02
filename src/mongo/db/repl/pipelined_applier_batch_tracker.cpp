// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/repl/pipelined_applier_batch_tracker.h"

#include "mongo/db/repl/pipelined_applier_otel_metrics.h"
#include "mongo/db/repl/repl_server_parameters_gen.h"
#include "mongo/db/validate/validate_state.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/duration.h"
#include "mongo/util/fail_point.h"

#include <chrono>
#include <utility>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kReplication

namespace mongo::repl {
namespace {

MONGO_FAIL_POINT_DEFINE(hangBeforePipelinedApplierBatchWait);
MONGO_FAIL_POINT_DEFINE(hangBeforePipelinedApplierIdleWait);
MONGO_FAIL_POINT_DEFINE(hangBeforePipelinedApplierCapacityWait);

}  // namespace

std::shared_ptr<std::atomic<uint32_t>> PipelinedApplierBatchTracker::addBatch(InflightBatch batch,
                                                                              uint32_t numWorkers) {
    invariant(!batch.remainingWorkers);
    auto remainingWorkers = std::make_shared<std::atomic<uint32_t>>(numWorkers);
    batch.remainingWorkers = remainingWorkers;
    {
        std::unique_lock lk(_mutex);
        invariant(!_shutdown);

        // Block until admission is allowed under both caps.
        auto maxOps = pipelinedApplierMaxInflightOps.loadRelaxed();
        auto maxBytes = pipelinedApplierMaxInflightBytes.loadRelaxed();

        if (backpressureNecessary(_inflightOpCount, _inflightBytes, maxOps, maxBytes)) {
            auto _ = PipelinedApplyOtelMetrics::Timers::backpressureMicros();
            if (MONGO_unlikely(hangBeforePipelinedApplierCapacityWait.shouldFail())) {
                hangBeforePipelinedApplierCapacityWait.pauseWhileSet();
            }
            boost::optional<BackpressureReason> reason;
            const auto underThreshold = [&] {
                maxOps = pipelinedApplierMaxInflightOps.loadRelaxed();
                maxBytes = pipelinedApplierMaxInflightBytes.loadRelaxed();
                reason = backpressureNecessary(_inflightOpCount, _inflightBytes, maxOps, maxBytes);
                return !reason;
            };
            // Emit a log message after having waited for 1sec, 30sec, 1hr, and 24hrs.
            const std::array logFrequencies{
                Seconds(1).toSystemDuration(),
                Seconds(30).toSystemDuration() - Seconds(1).toSystemDuration(),
                Hours(1).toSystemDuration() - Seconds(30).toSystemDuration(),
                Hours(24).toSystemDuration() - Hours(1).toSystemDuration(),
            };
            const auto start = Date_t::now();
            for (const auto& duration : logFrequencies) {
                if (_capacityCv.wait_for(lk, duration, underThreshold)) {
                    break;
                }
                invariant(reason);
                LOGV2(13478000,
                      "Pipelined oplog applier backpressure triggered, waiting for the inflight "
                      "batch queue count/bytes to drop under threshold before enqueuing further",
                      "opsOverThreshold"_attr = reason->opsOverThreshold,
                      "bytesOverThreshold"_attr = reason->bytesOverThreshold,
                      "opsThreshold"_attr = maxOps,
                      "byteThreshold"_attr = maxBytes,
                      "timeBlocked"_attr = Date_t::now() - start);
                // If this is the last duration in the loop, perform an unbounded wait.
                if (duration == logFrequencies.back()) {
                    _capacityCv.wait(lk, underThreshold);
                }
            }
        }
        const auto batchBytes = batch.batchBytes;
        const auto batchOpCount = batch.batchOpCount;
        batch.constructionTime = std::chrono::steady_clock::now();
        _inflightBatches.push_back(std::move(batch));
        _inflightBytes += batchBytes;
        _inflightOpCount += batchOpCount;
    }
    // It's possible to enqueue a batch with zero remaining workers, with the intention of advancing
    // lastApplied immediately.
    _cv.notify_one();
    return remainingWorkers;
}

boost::optional<PipelinedApplierBatchTracker::BackpressureReason>
PipelinedApplierBatchTracker::backpressureNecessary(uint64_t opCount,
                                                    uint64_t byteCount,
                                                    uint64_t opLimit,
                                                    uint64_t byteLimit) {
    auto opsOverThreshold = opCount - std::min(opCount, opLimit);
    auto bytesOverThreshold = byteCount - std::min(byteCount, byteLimit);
    if (!opsOverThreshold && !bytesOverThreshold) {
        return {};
    }
    return {{.opsOverThreshold = opsOverThreshold, .bytesOverThreshold = bytesOverThreshold}};
}

void PipelinedApplierBatchTracker::onWorkerCompletion(
    const std::shared_ptr<std::atomic<uint32_t>>& remainingWorkers) {
    invariant(remainingWorkers);
    // A zero count marks the batch complete.
    auto previous = remainingWorkers->fetch_sub(1, std::memory_order_acq_rel);
    invariant(previous > 0);
    if (previous == 1) {
        // popCompletedBatch checks the front batch's counter while holding _mutex.
        // Taking the same mutex prevents notifying after it sees a nonzero count but before
        // it starts waiting on _cv.
        std::lock_guard lk(_mutex);
        _cv.notify_one();
    }
}

boost::optional<PipelinedApplierBatchTracker::InflightBatch>
PipelinedApplierBatchTracker::popCompletedBatch(Milliseconds maxWaitTime) {
    std::unique_lock lk(_mutex);
    invariant(!_advancerBusy);
    auto batchIsComplete = [&] {
        if (_inflightBatches.empty() ||
            _inflightBatches.front().remainingWorkers->load(std::memory_order_acquire) != 0) {
            // Pause after a false predicate check, with _mutex still held.
            hangBeforePipelinedApplierBatchWait.pauseWhileSet();
            return false;
        }
        return true;
    };
    if (!_cv.wait_for(
            lk, maxWaitTime.toSystemDuration(), [&] { return _shutdown || batchIsComplete(); }) ||
        _shutdown) {
        // Return an empty optional on shutdown or a timeout with an empty queue or incomplete front
        // batch.
        return boost::none;
    }
    auto batch = std::move(_inflightBatches.front());
    _inflightBatches.pop_front();
    invariant(_inflightBytes >= batch.batchBytes);
    _inflightBytes -= batch.batchBytes;
    invariant(_inflightOpCount >= batch.batchOpCount);
    _inflightOpCount -= batch.batchOpCount;
    // Popping and setting the busy flag are atomic with respect to a concurrent idle wait, as
    // waitUntilIdle takes the mutex.
    _advancerBusy = true;
    _capacityCv.notify_one();
    PipelinedApplyOtelMetrics::recordBatchPublishDelta(std::chrono::steady_clock::now() -
                                                       batch.constructionTime);
    return batch;
}

void PipelinedApplierBatchTracker::onBatchPublished() {
    std::lock_guard lk(_mutex);
    invariant(_advancerBusy);
    _advancerBusy = false;
    if (_inflightBatches.empty()) {
        _idleCv.notify_all();
    }
}

void PipelinedApplierBatchTracker::waitUntilIdle() {
    std::unique_lock lk(_mutex);
    _idleCv.wait(lk, [&] {
        if (_inflightBatches.empty() && !_advancerBusy) {
            return true;
        }
        hangBeforePipelinedApplierIdleWait.pauseWhileSet();
        return false;
    });
}

void PipelinedApplierBatchTracker::shutdown() {
    {
        std::lock_guard lk(_mutex);
        invariant(_inflightBatches.empty() && !_advancerBusy);
        _shutdown = true;
    }
    _cv.notify_one();
}

bool PipelinedApplierBatchTracker::isShutdown() const {
    std::lock_guard lk(_mutex);
    return _shutdown;
}

}  // namespace mongo::repl
