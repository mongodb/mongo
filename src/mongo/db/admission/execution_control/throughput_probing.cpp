// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/admission/execution_control/throughput_probing.h"

#include "mongo/base/error_codes.h"
#include "mongo/db/admission/execution_control/execution_admission_context.h"
#include "mongo/db/admission/execution_control/throughput_probing_gen.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/shard_role/lock_manager/dump_lock_manager.h"
#include "mongo/logv2/log.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/processinfo.h"
#include "mongo/util/scopeguard.h"
#include "mongo/util/testing_proctor.h"

#include <algorithm>
#include <cmath>
#include <utility>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kStorage

namespace mongo::admission::execution_control {
namespace throughput_probing {

Status validateInitialConcurrency(int32_t concurrency) {
    // This validator intentionally performs no validation. Strict validation here would cause
    // startup failures when server parameters are processed in an unpredictable order (e.g.,
    // initialConcurrency may be validated before minConcurrency or maxConcurrency are set).
    // Instead, validation and clamping are deferred to _initState(), which runs after all
    // parameters are initialized.
    return Status::OK();
}

Status validateMinConcurrency(int32_t concurrency) {
    if (concurrency < 1) {
        return {ErrorCodes::BadValue,
                "Throughput probing minimum concurrency cannot be less than 1"};
    }

    if (concurrency > gMaxConcurrency.load()) {
        return {ErrorCodes::BadValue,
                "Throughput probing minimum concurrency cannot be greater than maximum "
                "concurrency"};
    }

    return Status::OK();
}

Status validateMaxConcurrency(int32_t concurrency) {
    if (concurrency < gMinConcurrency.load()) {
        return {ErrorCodes::BadValue,
                "Throughput probing maximum concurrency cannot be less than minimum concurrency"};
    }

    return Status::OK();
}

}  // namespace throughput_probing

using namespace throughput_probing;

ThroughputProbing::ThroughputProbing(ServiceContext* svcCtx,
                                     TicketHolder* readTicketHolder,
                                     TicketHolder* writeTicketHolder)
    : _svcCtx(svcCtx),
      _readTicketHolder(readTicketHolder),
      _writeTicketHolder(writeTicketHolder),
      _timer(svcCtx->getTickSource()) {}

void ThroughputProbing::start() {
    std::lock_guard<std::mutex> lock(_mutex);

    _initState();

    auto client = _svcCtx->getService()->makeClient("ThroughputProbingInit");
    auto opCtx = client->makeOperationContext();
    _resetConcurrency(opCtx.get());

    if (!_job.isValid()) {
        _job = _svcCtx->getPeriodicRunner()->makeJob(
            PeriodicRunner::PeriodicJob{"ThroughputProbingTicketHolderMonitor",
                                        [this](Client* client) { _run(client); },
                                        Milliseconds{gConcurrencyAdjustmentIntervalMillis.load()},
                                        true /* isKillableByStepdown */});
        _job.start();
    }
}

void ThroughputProbing::stop() {
    std::lock_guard<std::mutex> lock(_mutex);

    if (_job.isValid()) {
        _job.stop();
        _job.detach();
    }
}

void ThroughputProbing::appendStats(BSONObjBuilder& builder) const {
    _stats.serialize(builder);
}

void ThroughputProbing::setPeriod(Milliseconds period) {
    std::lock_guard<std::mutex> lock(_mutex);
    if (_job.isValid()) {
        _job.setPeriod(period);
    }
}

Milliseconds ThroughputProbing::getPeriod() const {
    std::lock_guard<std::mutex> lock(_mutex);
    if (_job.isValid()) {
        return _job.getPeriod();
    }
    return Milliseconds{throughput_probing::gConcurrencyAdjustmentIntervalMillis.load()};
}

void ThroughputProbing::_run(Client* client) {
    try {
        auto opCtx = client->makeOperationContext();
        auto numFinishedProcessing = _readTicketHolder->numFinishedProcessing() +
            _writeTicketHolder->numFinishedProcessing();
        invariant(numFinishedProcessing >= _prevNumFinishedProcessing);

        // Initialize on first iteration.
        if (_prevNumFinishedProcessing < 0) {
            _prevNumFinishedProcessing = numFinishedProcessing;
            _timer.reset();
            return;
        }

        Microseconds elapsed = _timer.elapsed();
        if (elapsed == Microseconds{0}) {
            // The clock used to sleep between iterations may not be reliable, and thus the timer
            // may report that no time has elapsed. If this occurs, just wait for the next
            // iteration.
            return;
        }

        auto throughput = (numFinishedProcessing - _prevNumFinishedProcessing) /
            static_cast<double>(elapsed.count());

        switch (_state) {
            case ProbingState::kStable:
                _probeStable(opCtx.get(), throughput);
                break;
            case ProbingState::kUp:
                _probeUp(opCtx.get(), throughput);
                break;
            case ProbingState::kDown:
                _probeDown(opCtx.get(), throughput);
                break;
        }

        // Reset these with fresh values after we've made our adjustment to establish a better
        // cause-effect relationship.
        _prevNumFinishedProcessing = _readTicketHolder->numFinishedProcessing() +
            _writeTicketHolder->numFinishedProcessing();
        _timer.reset();
    } catch (const DBException& e) {
        LOGV2_WARNING(9999993, "Throughput Probing: shutting down", "error"_attr = e.toStatus());
    }
}

namespace {
// Computes the moving average by weighing 'newValue' with the provided 'weight'.
double expMovingAverage(double average, double newValue, double weight) {
    return (newValue * weight) + (average * (1 - weight));
}

std::pair<int32_t, int32_t> newReadWriteConcurrencies(double stableConcurrency, double step) {
    auto readPct = gReadWriteRatio.load();
    auto writePct = 1 - readPct;

    auto min = gMinConcurrency.load();
    auto max = gMaxConcurrency.load();

    auto clamp = [&](double pct) {
        return std::clamp(
            static_cast<int32_t>(std::round(stableConcurrency * pct * step)), min, max);
    };

    return {clamp(readPct), clamp(writePct)};
}
}  // namespace

void ThroughputProbing::_probeStable(OperationContext* opCtx, double throughput) {
    invariant(_state == ProbingState::kStable);
    LOGV2_DEBUG(7346000, 3, "Throughput Probing: stable", "throughput"_attr = throughput);

    // Record the baseline reading.
    _stableThroughput = throughput;

    auto readTotal = _readTicketHolder->outof();
    auto writeTotal = _writeTicketHolder->outof();
    auto readPeak = _readTicketHolder->getAndResetPeakUsed();
    auto writePeak = _writeTicketHolder->getAndResetPeakUsed();

    if ((readTotal < gMaxConcurrency.load() && readPeak >= readTotal) ||
        (writeTotal < gMaxConcurrency.load() && writePeak >= writeTotal)) {
        // At least one of the ticket pools is exhausted, so try increasing concurrency.
        _state = ProbingState::kUp;
        _increaseConcurrency(opCtx);
    } else if (readPeak > gMinConcurrency.load() || writePeak > gMinConcurrency.load()) {
        // Neither of the ticket pools are exhausted, so try decreasing concurrency to just
        // below the current level of usage.
        _state = ProbingState::kDown;
        _decreaseConcurrency(opCtx);
    }
    // Due to the time resize concurrency takes, increment after increase/decrease
    _stats.timesProbedStable.fetchAndAdd(1);
}

void ThroughputProbing::_probeUp(OperationContext* opCtx, double throughput) {
    invariant(_state == ProbingState::kUp);

    LOGV2_DEBUG(7346001, 3, "Throughput Probing: up", "throughput"_attr = throughput);

    if (throughput > _stableThroughput) {
        // Increasing concurrency caused throughput to increase, so use this information to
        // adjust our stable concurrency. We don't want to leave this at the current level.
        // Instead, we use this to update the moving average to avoid over-correcting on recent
        // measurements.
        auto concurrency = _readTicketHolder->outof() + _writeTicketHolder->outof();
        auto newConcurrency = expMovingAverage(
            _stableConcurrency, concurrency, gConcurrencyMovingAverageWeight.load());
        auto oldStableConcurrency = _stableConcurrency;

        _state = ProbingState::kStable;
        _stableThroughput = throughput;
        _stableConcurrency = newConcurrency;
        _resetConcurrency(opCtx);

        _stats.timesIncreased.fetchAndAdd(1);
        _stats.totalAmountIncreased.fetchAndAdd(_readTicketHolder->outof() +
                                                _writeTicketHolder->outof() - oldStableConcurrency);
    } else {
        // Increasing concurrency did not cause throughput to increase, so go back to stable and
        // get a new baseline to compare against.
        _state = ProbingState::kStable;
        _resetConcurrency(opCtx);
    }
    // Due to the time resize concurrency takes, increment after reset
    _stats.timesProbedUp.fetchAndAdd(1);
}

void ThroughputProbing::_probeDown(OperationContext* opCtx, double throughput) {
    invariant(_state == ProbingState::kDown);

    LOGV2_DEBUG(7346002, 3, "Throughput Probing: down", "throughput"_attr = throughput);

    if (throughput > _stableThroughput) {
        // Decreasing concurrency caused throughput to increase, so use this information to
        // adjust our stable concurrency. We don't want to leave this at the current level.
        // Instead, we use this to update the moving average to avoid over-correcting on recent
        // measurements.
        auto concurrency = _readTicketHolder->outof() + _writeTicketHolder->outof();
        auto newConcurrency = expMovingAverage(
            _stableConcurrency, concurrency, gConcurrencyMovingAverageWeight.load());
        auto oldStableConcurrency = _stableConcurrency;

        _state = ProbingState::kStable;
        _stableThroughput = throughput;
        _stableConcurrency = newConcurrency;
        _resetConcurrency(opCtx);

        _stats.timesDecreased.fetchAndAdd(1);
        _stats.totalAmountDecreased.fetchAndAdd(oldStableConcurrency - _readTicketHolder->outof() -
                                                _writeTicketHolder->outof());
    } else {
        // Decreasing concurrency did not cause throughput to increase, so go back to stable and
        // get a new baseline to compare against.
        _state = ProbingState::kStable;
        _resetConcurrency(opCtx);
    }
    // Due to the time resize concurrency takes, increment after reset
    _stats.timesProbedDown.fetchAndAdd(1);
}

ThroughputProbing::ResizeOutcome ThroughputProbing::_resize(OperationContext* opCtx,
                                                             TicketHolder* ticketholder,
                                                             int newTickets) {
    Timer timer;
    const int before = ticketholder->outof();
    const bool shrinking = newTickets < before;
    auto finishedBefore = ticketholder->numFinishedProcessing();
    const auto desc = ticketholder == _readTicketHolder ? "reads" : "writes";

    // A gradual shrink takes a ticket and does not release it. That acquire joins the same
    // ordered queue as client operations, and a released ticket is handed to a waiter already
    // queued. Waiting out the stall deadline cannot take the ticket back.
    if (shrinking && ticketholder->queued() > 0) {
        auto elapsed = timer.elapsed();
        _stats.resizeDurationMicros.fetchAndAdd(durationCount<Microseconds>(elapsed));
        LOGV2_WARNING(14224201,
                      "Throughput probing shrink stayed behind queued operations",
                      "ticketPool"_attr = desc,
                      "total"_attr = before,
                      "target"_attr = newTickets,
                      "queued"_attr = ticketholder->queued(),
                      "stableThroughput"_attr = _stableThroughput);
        if (_stableThroughput > 0) {
            return ResizeOutcome::kStalledProgressing;
        }
        return ResizeOutcome::kStalledSaturated;
    }

    auto deadline = Date_t::now() + Milliseconds(gStallDetectionTimeoutMs.load());
    auto success = ticketholder->resize(opCtx, newTickets, deadline);

    auto elapsed = timer.elapsed();
    _stats.resizeDurationMicros.fetchAndAdd(durationCount<Microseconds>(elapsed));

    if (success) {
        return ResizeOutcome::kCompleted;
    }

    auto throughput = ticketholder->numFinishedProcessing() - finishedBefore;
    if (throughput == 0) {
        LOGV2_WARNING(8373000,
                      "Unable to acquire a ticket within deadline, which indicates the "
                      "system is stalled",
                      "ticketPool"_attr = desc,
                      "total"_attr = ticketholder->outof(),
                      "target"_attr = newTickets,
                      "throughput"_attr = throughput,
                      "queued"_attr = ticketholder->queued(),
                      "stalled"_attr = elapsed);
    } else {
        LOGV2_WARNING(14224201,
                      "Throughput probing shrink stayed behind queued operations",
                      "ticketPool"_attr = desc,
                      "total"_attr = ticketholder->outof(),
                      "target"_attr = newTickets,
                      "throughput"_attr = throughput,
                      "queued"_attr = ticketholder->queued(),
                      "stalled"_attr = elapsed);
    }

    if (TestingProctor::instance().isEnabled()) {
        dumpLockManager();
    }

    // Completions per microsecond, matching _stableThroughput. A shrink that cannot take a ticket
    // back while work is still completing at the stable rate is the wrong direction: the pool is
    // full and the host is still making progress. A collapse in that rate is saturation, and the
    // caller must not open the pool.
    const auto elapsedMicros = durationCount<Microseconds>(elapsed);
    const double rate = elapsedMicros > 0 ? static_cast<double>(throughput) / elapsedMicros : 0;
    if (shrinking && _stableThroughput > 0 && rate >= _stableThroughput) {
        return ResizeOutcome::kStalledProgressing;
    }
    return ResizeOutcome::kStalledSaturated;
}

void ThroughputProbing::_applyTargets(OperationContext* opCtx, int newRead, int newWrite) {
    const auto readOutcome = _resize(opCtx, _readTicketHolder, newRead);
    const auto writeOutcome = _resize(opCtx, _writeTicketHolder, newWrite);
    if (_reversingStall || (readOutcome != ResizeOutcome::kStalledProgressing &&
                            writeOutcome != ResizeOutcome::kStalledProgressing)) {
        return;
    }

    // Open the pool by releasing tickets only. A target below the current pool would enter
    // acquire again, either behind the client queue or for another stall deadline.
    _reversingStall = true;
    ScopeGuard clearReversing([&] { _reversingStall = false; });

    auto [probeRead, probeWrite] =
        newReadWriteConcurrencies(_stableConcurrency, 1 + gStepMultiple.load());
    const int readNow = _readTicketHolder->outof();
    const int writeNow = _writeTicketHolder->outof();
    if (probeRead == readNow) {
        ++probeRead;
    }
    if (probeWrite == writeNow) {
        ++probeWrite;
    }
    if (probeRead < readNow) {
        probeRead = readNow;
    }
    if (probeWrite < writeNow) {
        probeWrite = writeNow;
    }
    if (probeRead == readNow && probeWrite == writeNow) {
        return;
    }

    _state = ProbingState::kUp;
    LOGV2_DEBUG(14224200,
                3,
                "Throughput Probing: stalled shrink while completions held, probing up",
                "stableThroughput"_attr = _stableThroughput,
                "readConcurrency"_attr = probeRead,
                "writeConcurrency"_attr = probeWrite);
    _applyTargets(opCtx, probeRead, probeWrite);
}

void ThroughputProbing::_resetConcurrency(OperationContext* opCtx) {
    auto [newReadConcurrency, newWriteConcurrency] =
        newReadWriteConcurrencies(_stableConcurrency, 1);

    _applyTargets(opCtx, newReadConcurrency, newWriteConcurrency);

    LOGV2_DEBUG(7796900,
                3,
                "Throughput Probing: reset concurrency to stable",
                "readConcurrency"_attr = _readTicketHolder->outof(),
                "writeConcurrency"_attr = _writeTicketHolder->outof());
}

void ThroughputProbing::_increaseConcurrency(OperationContext* opCtx) {
    auto [newReadConcurrency, newWriteConcurrency] =
        newReadWriteConcurrencies(_stableConcurrency, 1 + gStepMultiple.load());

    if (newReadConcurrency == _readTicketHolder->outof()) {
        ++newReadConcurrency;
    }
    if (newWriteConcurrency == _writeTicketHolder->outof()) {
        ++newWriteConcurrency;
    }

    _applyTargets(opCtx, newReadConcurrency, newWriteConcurrency);

    LOGV2_DEBUG(7796901,
                3,
                "Throughput Probing: increasing concurrency",
                "readConcurrency"_attr = _readTicketHolder->outof(),
                "writeConcurrency"_attr = _writeTicketHolder->outof());
}

void ThroughputProbing::_decreaseConcurrency(OperationContext* opCtx) {
    auto [newReadConcurrency, newWriteConcurrency] =
        newReadWriteConcurrencies(_stableConcurrency, 1 - gStepMultiple.load());

    if (newReadConcurrency == _readTicketHolder->outof()) {
        --newReadConcurrency;
    }
    if (newWriteConcurrency == _writeTicketHolder->outof()) {
        --newWriteConcurrency;
    }

    _applyTargets(opCtx, newReadConcurrency, newWriteConcurrency);

    LOGV2_DEBUG(7796902,
                3,
                "Throughput Probing: decreasing concurrency",
                "readConcurrency"_attr = _readTicketHolder->outof(),
                "writeConcurrency"_attr = _writeTicketHolder->outof());
}

void ThroughputProbing::_initState() {
    int32_t minTotalConcurrency = gMinConcurrency.load() * 2;
    int32_t maxTotalConcurrency = gMaxConcurrency.load() * 2;
    // Warn if the configured initial concurrency is outside the valid range. The value will be
    // clamped below, but users should be aware their setting was not honored. The valid range is
    // [2 * minConcurrency, 2 * maxConcurrency] because _stableConcurrency represents the TOTAL
    // concurrency (reads + writes combined), while min/max apply to each pool separately.
    if (gInitialConcurrency != 0 && gInitialConcurrency < minTotalConcurrency) {
        LOGV2_WARNING(11352800,
                      "Configured throughputProbingInitialConcurrency is below the minimum "
                      "allowed value and will be clamped",
                      "configured"_attr = gInitialConcurrency,
                      "minimum"_attr = minTotalConcurrency);
    }

    if (gInitialConcurrency != 0 && gInitialConcurrency > maxTotalConcurrency) {
        LOGV2_WARNING(11352801,
                      "Configured throughputProbingInitialConcurrency exceeds the maximum "
                      "allowed value and will be clamped",
                      "configured"_attr = gInitialConcurrency,
                      "maximum"_attr = maxTotalConcurrency);
    }

    _stableConcurrency = gInitialConcurrency
        ? std::clamp(gInitialConcurrency, minTotalConcurrency, maxTotalConcurrency)
        : std::clamp(static_cast<int32_t>(ProcessInfo::getNumLogicalCores() * 2),
                     minTotalConcurrency,
                     maxTotalConcurrency);
    _stableThroughput = 0;
    _state = ProbingState::kStable;
    _prevNumFinishedProcessing = -1;
}

void ThroughputProbing::Stats::serialize(BSONObjBuilder& builder) const {
    builder.append("timesDecreased", static_cast<long long>(timesDecreased.load()));
    builder.append("timesIncreased", static_cast<long long>(timesIncreased.load()));
    builder.append("totalAmountDecreased", static_cast<long long>(totalAmountDecreased.load()));
    builder.append("totalAmountIncreased", static_cast<long long>(totalAmountIncreased.load()));
    builder.append("resizeDurationMicros", static_cast<long long>(resizeDurationMicros.load()));
    builder.append("timesProbedStable", static_cast<long long>(timesProbedStable.load()));
    builder.append("timesProbedUp", static_cast<long long>(timesProbedUp.load()));
    builder.append("timesProbedDown", static_cast<long long>(timesProbedDown.load()));
}

}  // namespace mongo::admission::execution_control
