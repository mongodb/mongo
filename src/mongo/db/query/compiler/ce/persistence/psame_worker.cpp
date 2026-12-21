// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/ce/persistence/psame_worker.h"

#include "mongo/base/counter.h"
#include "mongo/base/error_codes.h"
#include "mongo/db/admission/execution_control/execution_admission_context.h"
#include "mongo/db/client.h"
#include "mongo/db/commands/server_status/server_status_metric.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/query/compiler/ce/persistence/persistent_stats_manager.h"
#include "mongo/logv2/log.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/scopeguard.h"

#include <utility>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQueryCE

namespace mongo {
namespace {
MONGO_FAIL_POINT_DEFINE(hangPSAMEWorkerBeforeDispatch);
MONGO_FAIL_POINT_DEFINE(hangPSAMEWorkerBeforeDequeue);
MONGO_FAIL_POINT_DEFINE(psameWorkerWaitingForRunnable);
MONGO_FAIL_POINT_DEFINE(psameWorkerSkippedDisabledTask);

auto& isRunningMetric = *MetricBuilder<Atomic64Metric>{"persistentStats.PSAME.isRunning"};
// Standalones act as primaries for PSAME, even when automation is disabled.
auto& isPrimaryMetric = *MetricBuilder<Atomic64Metric>{"persistentStats.PSAME.isPrimary"};
}  // namespace

PSAMEWorker::PSAMEWorker(Service* service,
                         PSAMEQueue& queue,
                         std::unique_ptr<PSAMETaskExecutor> executor,
                         bool runnable)
    : _service(service), _queue(queue), _executor(std::move(executor)), _runnable(runnable) {
    tassert(13542005, "PSAMEWorker requires a service", _service);
    tassert(13542006, "PSAMEWorker requires an executor", _executor);
}

PSAMEWorker::~PSAMEWorker() {
    shutdown();
    join();
}

void PSAMEWorker::start() {
    std::lock_guard lk(_mutex);
    tassert(
        13542007, "PSAMEWorker must start once and before shutdown", _state == State::kNotStarted);
    _thread = stdx::thread([this] { _run(); });
    _state = State::kStarting;
}

void PSAMEWorker::cancelCurrentTask() {
    std::lock_guard lk(_mutex);
    _cancelCurrentTask(lk);
}

void PSAMEWorker::_cancelCurrentTask(WithLock) {
    if (_opCtx) {
        std::lock_guard<Client> clientLock(*_opCtx->getClient());
        _opCtx->markKilled(ErrorCodes::Interrupted);
    }
}

void PSAMEWorker::setRunnable(bool runnable) {
    std::lock_guard lk(_mutex);
    _runnable = runnable;
    isPrimaryMetric.set(runnable && _state == State::kRunning);
    if (!runnable) {
        _cancelCurrentTask(lk);
    }
    _runnabilityStateChanged.notify_all();
}

void PSAMEWorker::shutdown() {
    std::lock_guard lk(_mutex);
    _state = State::kShutdown;
    _queue.close();
    _cancelCurrentTask(lk);
    _runnabilityStateChanged.notify_all();
}

void PSAMEWorker::join() {
    if (_thread.joinable()) {
        _thread.join();
    }
}

void PSAMEWorker::_run() {
    ThreadClient client("PSAMEWorker", _service);
    {
        std::lock_guard lk(_mutex);
        if (_state == State::kShutdown) {
            return;
        }
        _state = State::kRunning;
        isRunningMetric.set(1);
        isPrimaryMetric.set(_runnable);
    }
    ScopeGuard onExit([&] {
        std::lock_guard lk(_mutex);
        _state = State::kShutdown;
        isPrimaryMetric.set(0);
        isRunningMetric.set(0);
    });

    while (true) {
        // Use a fresh opCtx so cancellation and other per-operation state do not affect later
        // tasks.
        auto opCtx = client->makeOperationContext();
        ExecutionAdmissionContext::get(opCtx.get())
            .setTaskType(opCtx.get(), ExecutionAdmissionContext::TaskType::Background);
        // Clear the published pointer before 'opCtx' is destroyed, even on errors, so cancellation
        // cannot access freed memory.
        ScopeGuard clearOpCtx([&] {
            try {
                std::lock_guard lk(_mutex);
                _opCtx = nullptr;
            } catch (...) {
                // If locking the mutex fails, something has gone wrong and we cannot recover
                // from this state.
                invariant(false,
                          exceptionToStatus()
                              .withContext("Failed to clear PSAME worker operation context")
                              .toString());
            }
        });

        try {
            {
                std::unique_lock lk(_mutex);
                if (_state == State::kShutdown) {
                    return;
                }
                _opCtx = opCtx.get();
                if (!_runnable) {
                    psameWorkerWaitingForRunnable.shouldFail();
                }
                // 'lk' is released while we wait.
                opCtx->waitForConditionOrInterrupt(_runnabilityStateChanged, lk, [&] {
                    return _state == State::kShutdown || _runnable;
                });
                if (_state == State::kShutdown) {
                    return;
                }
            }
            hangPSAMEWorkerBeforeDequeue.pauseWhileSet(opCtx.get());
            auto task = _queue.pop(opCtx.get());
            hangPSAMEWorkerBeforeDispatch.pauseWhileSet();
            // Cancellation or shutdown may interrupt opCtx after dequeue; check before executing
            // the task.
            opCtx->checkForInterrupt();
            if (!isPSAMEEnabled(opCtx.get())) {
                psameWorkerSkippedDisabledTask.shouldFail();
                continue;
            }
            iassert(_executor->run(opCtx.get(), std::move(task)));
        } catch (const DBException& ex) {
            // TODO SERVER-135432: Record metrics for interrupted and failed PSAME operations.
            // TODO SERVER-141492: Have PSAMEService handle worker exit and decide whether to
            // restart.
            if (ex.code() == ErrorCodes::ClientMarkedKilled ||
                ex.code() == ErrorCodes::InterruptedAtShutdown ||
                ex.code() == ErrorCodes::ProducerConsumerQueueEndClosed) {
                return;
            }
            if (ErrorCodes::isInterruption(ex.code())) {
                LOGV2_DEBUG(
                    13542003, 1, "PSAME operation interrupted", "error"_attr = ex.toStatus());
            } else {
                LOGV2_WARNING(13542004, "PSAME task failed", "error"_attr = ex.toStatus());
            }
        } catch (...) {
            invariant(
                false,
                exceptionToStatus().withContext("Unexpected exception in PSAME worker").toString());
        }
    }
}

}  // namespace mongo
