// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/operation_context.h"
#include "mongo/stdx/condition_variable.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/concurrency/with_lock.h"
#include "mongo/util/functional.h"

#include <deque>
#include <mutex>

namespace mongo {

/**
 * A FIFO queue whose consumers are admitted only while fewer than `limit` previously admitted
 * tasks are still running. The limit may be changed at any time; a limit of zero admits nothing.
 */
template <typename T>
class ConcurrencyLimitedQueue {
public:
    class Slot {
    public:
        explicit Slot(unique_function<void()> release) : _release(std::move(release)) {}
        Slot(Slot&& other) noexcept : _release(std::move(other._release)) {}
        ~Slot() {
            if (_release) {
                _release();
            }
        }

    private:
        unique_function<void()> _release;
    };

    struct Admitted {
        T task;
        Slot slot;
    };

    explicit ConcurrencyLimitedQueue(size_t limit,
                                     unique_function<void()> onWaitingForSlot = nullptr)
        : _limit(limit), _onWaitingForSlot(std::move(onWaitingForSlot)) {}

    /**
     * Appends a task to the back of the queue.
     */
    void push(T task) {
        std::lock_guard<std::mutex> lock(_mutex);
        _queue.push_back(std::move(task));
        _cv.notify_all();
    }

    /**
     * Appends a task to the front of the queue.
     */
    void pushFront(T task) {
        std::lock_guard<std::mutex> lock(_mutex);
        _queue.push_front(std::move(task));
        _cv.notify_all();
    }

    /**
     * Changes the concurrency limit and wakes any waiter so it re-evaluates admission.
     */
    void setLimit(size_t limit) {
        std::lock_guard<std::mutex> lock(_mutex);
        _limit = limit;
        _cv.notify_all();
    }

    long long size() const {
        std::lock_guard<std::mutex> lock(_mutex);
        return _queue.size();
    }

    /**
     * Blocks until a task is queued and a slot is free, then returns the front task together with
     * its slot. Throws if the operation context is interrupted.
     */
    Admitted waitForAdmittedTask(OperationContext* opCtx) {
        std::unique_lock<std::mutex> lock(_mutex);

        opCtx->waitForConditionOrInterrupt(_cv, lock, [&] {
            const bool hasQueuedWork = !_queue.empty();
            const bool hasAvailableSlot = _inFlightCount < _limit;
            if (hasQueuedWork && !hasAvailableSlot && _onWaitingForSlot) {
                _onWaitingForSlot();
            }
            return hasQueuedWork && hasAvailableSlot;
        });

        T task = std::move(_queue.front());
        _queue.pop_front();
        return Admitted{std::move(task), _acquireSlot(lock)};
    }

    StatusWith<Admitted> tryWaitForAdmittedTask(OperationContext* opCtx) {
        try {
            return waitForAdmittedTask(opCtx);
        } catch (const DBException& e) {
            return e.toStatus();
        }
    }

private:
    Slot _acquireSlot(WithLock) {
        ++_inFlightCount;
        return Slot([this] { _releaseSlot(); });
    }
    void _releaseSlot() {
        std::lock_guard<std::mutex> lock(_mutex);
        tassertNoThrow(ErrorCodes::InternalError,
                       "Number of inflight tasks cannot be decremented with no task inflight.",
                       _inFlightCount > 0);
        --_inFlightCount;
        _cv.notify_all();
    }

    mutable std::mutex _mutex;
    /*
     * Condition variable notified when:
     * - A new task is scheduled (the queue size has increased by one)
     * - An inflight task has been dropped
     * - The limit has been changed
     */
    stdx::condition_variable _cv;
    std::deque<T> _queue;
    size_t _inFlightCount{0};
    size_t _limit;
    unique_function<void()> _onWaitingForSlot;
};
}  // namespace mongo
