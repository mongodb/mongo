// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/s/concurrency_limited_queue.h"

#include "mongo/base/error_codes.h"
#include "mongo/db/client.h"
#include "mongo/db/service_context_test_fixture.h"
#include "mongo/platform/atomic.h"
#include "mongo/stdx/thread.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/future.h"

#include <boost/optional/optional.hpp>

namespace mongo {
namespace {

class ConcurrencyLimitedQueueTest : public ServiceContextTest {
protected:
    using Queue = ConcurrencyLimitedQueue<int>;

    // Hook for the queue's onWaitingForSlot argument. It runs when a waiter finds queued work
    // but no free slot, which lets tests wait for "the waiter is blocked" without sleeping.
    unique_function<void()> onBlocked() {
        return [this] {
            bool expected = false;
            if (_blockedFired.compareAndSwap(&expected, true)) {
                _blocked.promise.emplaceValue();
            }
        };
    }

    // Returns once a waiter has found queued work but no free slot.
    void waitUntilBlocked() {
        _blocked.future.get();
    }

    // Blocks in waitForAdmittedTask on the calling thread and returns the admitted task. The
    // slot is released as soon as this returns.
    int waitForTask(Queue& queue) {
        auto opCtx = makeOperationContext();
        return queue.waitForAdmittedTask(opCtx.get()).task;
    }

    // Same as waitForTask, for a new thread that doesn't have a Client yet.
    int waitForTaskOnNewThread(Queue& queue) {
        ThreadClient tc("ConcurrencyLimitedQueueTest", getService());
        return waitForTask(queue);
    }

private:
    Atomic<bool> _blockedFired{false};
    PromiseAndFuture<void> _blocked = makePromiseFuture<void>();
};

TEST_F(ConcurrencyLimitedQueueTest, AdmitsTasksInFifoOrder) {
    Queue queue(1);
    for (int task : {1, 2, 3}) {
        queue.push(task);
    }

    for (int expected : {1, 2, 3}) {
        ASSERT_EQ(expected, waitForTask(queue));
    }
}

TEST_F(ConcurrencyLimitedQueueTest, RequeuedTaskIsAdmittedNext) {
    Queue queue(1);
    queue.push(1);
    queue.push(2);
    queue.pushFront(3);

    // pushFront puts 3 ahead of the tasks already queued, which keep their FIFO order.
    for (int expected : {3, 1, 2}) {
        ASSERT_EQ(expected, waitForTask(queue));
    }
}

TEST_F(ConcurrencyLimitedQueueTest, AdmitsUpToLimitBeforeBlocking) {
    Queue queue(2, onBlocked());
    for (int task : {1, 2, 3}) {
        queue.push(task);
    }

    auto opCtx = makeOperationContext();
    boost::optional<Queue::Admitted> first, second;
    first.emplace(queue.waitForAdmittedTask(opCtx.get()));
    second.emplace(queue.waitForAdmittedTask(opCtx.get()));  // Both slots are free: no blocking.
    ASSERT_EQ(1, first->task);
    ASSERT_EQ(2, second->task);

    int third = 0;
    stdx::thread waiter([&] { third = waitForTaskOnNewThread(queue); });
    waitUntilBlocked();  // Both slots are held, so the third wait blocks.

    first.reset();  // Releasing one slot admits task 3.
    waiter.join();
    ASSERT_EQ(3, third);
}

TEST_F(ConcurrencyLimitedQueueTest, SetLimitWakesBlockedWaiter) {
    Queue queue(0, onBlocked());  // A limit of zero admits nothing.
    queue.push(1);

    int task = 0;
    stdx::thread waiter([&] { task = waitForTaskOnNewThread(queue); });
    waitUntilBlocked();

    queue.setLimit(1);
    waiter.join();
    ASSERT_EQ(1, task);
}

TEST_F(ConcurrencyLimitedQueueTest, WaitThrowsWhenInterrupted) {
    Queue queue(1);
    auto opCtx = makeOperationContext();
    opCtx->markKilled(ErrorCodes::Interrupted);

    ASSERT_THROWS_CODE(
        queue.waitForAdmittedTask(opCtx.get()), DBException, ErrorCodes::Interrupted);
}

}  // namespace
}  // namespace mongo
