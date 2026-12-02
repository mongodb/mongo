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
        std::lock_guard lk(_mutex);
        invariant(!_shutdown);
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
    invariant(opLimit > 0 && byteLimit > 0);
    if (opCount < opLimit && byteCount < byteLimit) {
        return {};
    }
    auto opsOverThreshold = opCount > opLimit ? opCount - opLimit : 0;
    auto bytesOverThreshold = byteCount > byteLimit ? byteCount - byteLimit : 0;
    return {{.opsOverThreshold = opsOverThreshold,
             .bytesOverThreshold = bytesOverThreshold,
             .opLimit = opLimit,
             .byteLimit = byteLimit}};
}

boost::optional<PipelinedApplierBatchTracker::BackpressureReason>
PipelinedApplierBatchTracker::backpressureNecessary() const {
    std::lock_guard lk(_mutex);
    return backpressureNecessary(_inflightOpCount,
                                 _inflightBytes,
                                 pipelinedApplierMaxInflightOps.loadRelaxed(),
                                 pipelinedApplierMaxInflightBytes.loadRelaxed());
}

boost::optional<PipelinedApplierBatchTracker::BackpressureReason>
PipelinedApplierBatchTracker::waitForCapacity(Date_t deadline) {
    std::unique_lock lk(_mutex);
    boost::optional<BackpressureReason> reason;
    const auto ready = [&] {
        reason = backpressureNecessary(_inflightOpCount,
                                       _inflightBytes,
                                       pipelinedApplierMaxInflightOps.loadRelaxed(),
                                       pipelinedApplierMaxInflightBytes.loadRelaxed());
        if (!reason) {
            return true;
        }
        // Pause with a false predicate and the mutex held, immediately before waiting.
        hangBeforePipelinedApplierCapacityWait.pauseWhileSet();
        return false;
    };
    if (deadline == Date_t::max()) {
        _capacityCv.wait(lk, ready);
    } else {
        _capacityCv.wait_until(lk, deadline.toSystemTimePoint(), ready);
    }
    return reason;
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
