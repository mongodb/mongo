// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/operation_context.h"
#include "mongo/db/query/compiler/ce/persistence/psame_queue.h"
#include "mongo/db/query/compiler/ce/persistence/psame_task_executor.h"
#include "mongo/db/service_context.h"
#include "mongo/stdx/condition_variable.h"
#include "mongo/stdx/thread.h"
#include "mongo/util/concurrency/with_lock.h"
#include "mongo/util/modules.h"

#include <memory>
#include <mutex>

namespace mongo {

/**
 * Consumes PSAME tasks on one background thread.
 * Shutdown closes the queue and cancels in-flight work instead of draining pending tasks.
 */
class [[MONGO_MOD_PUBLIC]] PSAMEWorker {
public:
    // 'queue' must outlive the worker, including its destructor.
    PSAMEWorker(Service* service,
                PSAMEQueue& queue,
                std::unique_ptr<PSAMETaskExecutor> executor,
                bool runnable = true);
    ~PSAMEWorker();

    // Starts once, before shutdown. The owner serializes lifecycle calls;
    // shutdown() and cancelCurrentTask() may overlap worker execution.
    void start();

    // Interrupts the current task (or dequeue wait), without stopping future tasks.
    void cancelCurrentTask();

    // Pausing interrupts current work; resuming permits subsequent tasks without reopening the
    // queue.
    void setRunnable(bool runnable);

    // Idempotently closes the queue and interrupts active work.
    void shutdown();

    // Waits for exit. Call shutdown() first unless the worker has already stopped.
    void join();

private:
    // kShutdown means shutdown was requested or the worker exited on its own.
    enum class State { kNotStarted, kStarting, kRunning, kShutdown };

    void _run();
    void _cancelCurrentTask(WithLock);

    Service* const _service;
    PSAMEQueue& _queue;
    const std::unique_ptr<PSAMETaskExecutor> _executor;

    std::mutex _mutex;
    State _state = State::kNotStarted;
    bool _runnable;
    stdx::condition_variable _runnabilityStateChanged;
    // Published only while the operation context is alive; protected by '_mutex'.
    OperationContext* _opCtx = nullptr;
    stdx::thread _thread;
};

}  // namespace mongo
