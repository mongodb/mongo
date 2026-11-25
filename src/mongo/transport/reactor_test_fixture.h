// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/logv2/log.h"
#include "mongo/platform/atomic.h"
#include "mongo/transport/transport_layer.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/concurrency/notification.h"
#include "mongo/util/concurrency/thread_name.h"
#include "mongo/util/duration.h"
#include "mongo/util/future.h"
#include "mongo/util/time_support.h"

#include <vector>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kTest

namespace mongo::transport {

class ReactorTestFixture : public unittest::Test {
public:
    virtual TransportLayer* getTransportLayer() = 0;

    void runTestWithReactor(
        std::function<void(ReactorHandle, Atomic<bool>&, Notification<void>*)> testBody) {
        Atomic<bool> inDraining{false};
        Notification<void> shutdown;
        auto reactor = getTransportLayer()->getReactor(TransportLayer::kNewReactor);
        auto reactorThread = stdx::thread([&] {
            setThreadName(fmt::format("{}-reactor-test", getTransportLayer()->getNameForLogging()));
            LOGV2(9715100, "running reactor");
            reactor->run();
            LOGV2(9715101, "reactor stopped, draining");
            inDraining.swap(true);
            reactor->drain();
            LOGV2(9715102, "reactor drain complete");
            shutdown.set();
        });

        testBody(reactor, inDraining, &shutdown);

        reactorThread.join();
    }

    void testBasicSchedule() {
        runTestWithReactor([](ReactorHandle reactor, Atomic<bool>&, Notification<void>* shutdown) {
            auto pf = makePromiseFuture<void>();
            reactor->schedule([&](Status status) { pf.promise.setFrom(status); });

            ASSERT_OK(std::move(pf.future).getNoThrow());

            reactor->stop();
            shutdown->get();
        });
    }

    void testDrainTask() {
        runTestWithReactor(
            [](ReactorHandle reactor, Atomic<bool>& inDraining, Notification<void>* shutdown) {
                Notification<void> stopCalled;
                auto pf1 = makePromiseFuture<bool>();
                reactor->schedule([&](Status status) {
                    stopCalled.get();

                    if (!status.isOK()) {
                        pf1.promise.setError(status);
                    }
                    pf1.promise.setWith([&] { return inDraining.load(); });
                });

                auto pf2 = makePromiseFuture<bool>();
                reactor->schedule([&](Status status) {
                    stopCalled.get();

                    if (!status.isOK()) {
                        pf2.promise.setError(status);
                    }
                    pf2.promise.setWith([&] { return inDraining.load(); });
                });

                reactor->stop();
                stopCalled.set();

                /**
                 * The only guaranteed ordering between the first task running, the second task
                 * running, and stop() getting called is that at least one task will run after
                 * stop() was called (and stopCalled was set). That is ok, because this test just
                 * cares that at least one task was executed during drain()-- because of this, we
                 * just assert that both tasks ran successfully and that at least one of the tasks
                 * executed while inDraining is true.
                 */
                StatusWith<bool> res1 = std::move(pf1.future).getNoThrow();
                StatusWith<bool> res2 = std::move(pf2.future).getNoThrow();
                ASSERT_OK(res1.getStatus());
                ASSERT_OK(res2.getStatus());
                ASSERT_TRUE(res1.getValue() || res2.getValue());

                shutdown->get();
            });
    }

    void testRecordsTaskStats() {
        runTestWithReactor([](ReactorHandle reactor, Atomic<bool>&, Notification<void>* shutdown) {
            auto pf = makePromiseFuture<void>();
            reactor->schedule([&](Status status) { pf.promise.setFrom(status); });

            ASSERT_OK(std::move(pf.future).getNoThrow());

            // Give the reactor stats enough time to update.
            sleepmillis(100);

            // No need to test the functionality of ExecutorStats, but we should ensure the reactor
            // properly monitors tasks via wrapTask.
            BSONObjBuilder bob;
            reactor->appendStats(bob);
            auto stats = bob.obj();
            ASSERT_EQ(stats.getField("scheduled").numberLong(), 1);
            ASSERT_EQ(stats.getField("executed").numberLong(), 1);

            reactor->stop();
            shutdown->get();
        });
    }

    void testOnReactorThread() {
        runTestWithReactor([](ReactorHandle reactor, Atomic<bool>&, Notification<void>* shutdown) {
            auto pf = makePromiseFuture<bool>();
            reactor->schedule([&](Status status) {
                pf.promise.setWith([&] { return reactor->onReactorThread(); });
            });

            ASSERT_TRUE(std::move(pf.future).getNoThrow().getValue());
            ASSERT_FALSE(reactor->onReactorThread());

            reactor->stop();
            shutdown->get();
        });
    }

    /**
     * Regression test for the bug where schedule() could execute a task on the thread that called
     * schedule() instead of on the reactor thread. Tasks scheduled concurrently from foreign
     * threads must all observe that they are running on the reactor thread (with Status::OK()).
     */
    void testScheduledTasksRunOnReactorThreadFromOtherThreads() {
        runTestWithReactor([](ReactorHandle reactor, Atomic<bool>&, Notification<void>* shutdown) {
            constexpr int kNumThreads = 4;
            constexpr int kTasksPerThread = 200;
            constexpr int kTotalTasks = kNumThreads * kTasksPerThread;

            Atomic<int> tasksCompleted{0};
            Atomic<bool> allRanOnReactorThread{true};
            Atomic<bool> allStatusOk{true};
            PromiseAndFuture<void> allDone = makePromiseFuture<void>();
            std::vector<stdx::thread> threads;
            threads.reserve(kNumThreads);
            for (int threadIdx = 0; threadIdx < kNumThreads; ++threadIdx) {
                threads.emplace_back([&] {
                    for (int i = 0; i < kTasksPerThread; ++i) {
                        reactor->schedule([&](Status status) {
                            if (!status.isOK()) {
                                allStatusOk.store(false);
                            }
                            if (!reactor->onReactorThread()) {
                                allRanOnReactorThread.store(false);
                            }
                            if (tasksCompleted.fetchAndAdd(1) == kTotalTasks - 1) {
                                allDone.promise.emplaceValue();
                            }
                        });
                    }
                });
            }
            for (auto& thread : threads) {
                thread.join();
            }

            // Wait for all of the scheduled tasks.
            ASSERT_OK(std::move(allDone.future).getNoThrow());
            ASSERT_TRUE(allRanOnReactorThread.load());
            ASSERT_TRUE(allStatusOk.load());

            reactor->stop();
            shutdown->get();
        });
    }

    /**
     * A task that schedules another task from the reactor thread: both tasks must run on the
     * reactor thread, in the order in which they were scheduled.
     */
    void testTaskScheduledFromTaskRunsOnReactorThread() {
        using unittest::match::ElementsAre;
        runTestWithReactor([](ReactorHandle reactor, Atomic<bool>&, Notification<void>* shutdown) {
            std::vector<int> executionOrder;
            Atomic<bool> bothRanOnReactorThread{true};
            PromiseAndFuture<void> pf = makePromiseFuture<void>();

            reactor->schedule([&](Status status) {
                if (!status.isOK() || !reactor->onReactorThread()) {
                    bothRanOnReactorThread.store(false);
                }
                reactor->schedule([&](Status innerStatus) {
                    if (!innerStatus.isOK() || !reactor->onReactorThread()) {
                        bothRanOnReactorThread.store(false);
                    }
                    executionOrder.push_back(1);
                    pf.promise.emplaceValue();
                });
                executionOrder.push_back(0);
            });

            ASSERT_OK(std::move(pf.future).getNoThrow());
            reactor->stop();
            shutdown->get();

            EXPECT_TRUE(bothRanOnReactorThread.load());
            EXPECT_THAT(executionOrder, ElementsAre(0, 1));
        });
    }

    /**
     * A task that continuously reschedules itself must not starve completion queue processing: a
     * timer armed while the task is rescheduling itself must still fire.
     */
    void testSelfReschedulingTaskDoesNotStarveTimers() {
        runTestWithReactor([](ReactorHandle reactor, Atomic<bool>&, Notification<void>* shutdown) {
            const auto giveUpAt = Date_t::now() + Seconds(5);
            auto timer = reactor->makeTimer();
            Atomic<bool> timerFired{false};
            PromiseAndFuture<bool> result = makePromiseFuture<bool>();

            std::function<void(Status)> spin = [&](Status) {
                if (timerFired.load()) {
                    result.promise.emplaceValue(true);
                    return;
                }
                if (Date_t::now() > giveUpAt) {
                    result.promise.emplaceValue(false);
                    return;
                }
                reactor->schedule([&](Status s) { spin(s); });
            };
            reactor->schedule([&](Status s) { spin(s); });

            timer->waitUntil(Date_t::now() + Milliseconds(10)).getAsync([&](Status) {
                timerFired.store(true);
            });

            bool timerFiredWhileRescheduling = std::move(result.future).getNoThrow().getValue();

            reactor->stop();
            shutdown->get();

            EXPECT_TRUE(timerFiredWhileRescheduling);
        });
    }

    /**
     * A task scheduled after stop() must fail immediately with ShutdownInProgress without waiting
     * for drain() to run or finish, so shutdown cannot stall behind pending reactor work.
     */
    void testScheduleAfterStopFailsImmediately() {
        runTestWithReactor([](ReactorHandle reactor, Atomic<bool>&, Notification<void>* shutdown) {
            Notification<void> blockerStarted;
            Notification<void> releaseBlocker;
            auto queuedTaskPf = makePromiseFuture<void>();
            reactor->schedule([&](Status) {
                blockerStarted.set();
                releaseBlocker.get();
            });
            reactor->schedule([&](Status status) { queuedTaskPf.promise.setFrom(status); });
            blockerStarted.get();

            reactor->stop();

            // The reactor thread is blocked in the current task and we are post-shutdown, so
            // scheduling should fail immediately.
            auto pf = makePromiseFuture<void>();
            reactor->schedule([&](Status status) { pf.promise.setFrom(status); });
            Status postStopStatus = std::move(pf.future).getNoThrow();

            // Expect that our extra queued task is still in FIFO order
            EXPECT_FALSE(queuedTaskPf.future.isReady());
            releaseBlocker.set();
            shutdown->get();

            EXPECT_EQ(postStopStatus.code(), ErrorCodes::ShutdownInProgress);
            // Expect that our extra task queued pre-shutdown returned to the task queued and drains
            EXPECT_OK(std::move(queuedTaskPf.future).getNoThrow());
        });
    }

    void testScheduleOnReactorAfterShutdownFails() {
        runTestWithReactor([](ReactorHandle reactor, Atomic<bool>&, Notification<void>* shutdown) {
            Notification<void> firstTask;
            reactor->schedule([&](Status s) {
                LOGV2(9715103, "first task scheduled", "status"_attr = s);
                firstTask.set();
            });
            firstTask.get();

            LOGV2(9715104, "shutting down reactor");
            reactor->stop();
            shutdown->get();

            auto pf = makePromiseFuture<void>();
            reactor->schedule([&](Status status) { pf.promise.setFrom(status); });

            ASSERT_EQ(std::move(pf.future).getNoThrow(), ErrorCodes::ShutdownInProgress);
        });
    }

    void testBasicTimer() {
        runTestWithReactor([](ReactorHandle reactor, Atomic<bool>&, Notification<void>* shutdown) {
            auto timer = reactor->makeTimer();

            auto pf = makePromiseFuture<void>();
            timer->waitUntil(Date_t::now() + Seconds(1)).getAsync([&](Status s) {
                std::move(pf.promise).setFrom(s);
            });

            ASSERT_OK(std::move(pf.future).getNoThrow());

            reactor->stop();
            shutdown->get();
        });
    }

    void testBasicTimerCancel() {
        runTestWithReactor([](ReactorHandle reactor, Atomic<bool>&, Notification<void>* shutdown) {
            auto timer = reactor->makeTimer();
            auto timeout = Seconds(5);

            auto pf = makePromiseFuture<void>();
            timer->waitUntil(Date_t::now() + timeout).getAsync([&](Status s) {
                std::move(pf.promise).setFrom(s);
            });

            timer->cancel();

            auto now = Date_t::now();
            ASSERT_EQ(std::move(pf.future).getNoThrow().code(), ErrorCodes::CallbackCanceled);
            ASSERT_LT(Date_t::now() - now, timeout);

            reactor->stop();
            shutdown->get();
        });
    }

    void testSchedulingTwiceOnTimerCancelsFirstOne() {
        runTestWithReactor([](ReactorHandle reactor, Atomic<bool>&, Notification<void>* shutdown) {
            auto timer = reactor->makeTimer();

            LOGV2(10075001, "Setting first timer");
            auto fut1 = timer->waitUntil(Date_t::now() + Seconds(60)).tapAll([&](Status s) {
                LOGV2(10075003, "First timer finished", "status"_attr = s);
            });

            LOGV2(10075002, "Resetting timer");
            auto fut2 = timer->waitUntil(Date_t::now() + Milliseconds(250)).tapAll([&](Status s) {
                LOGV2(10075004, "Second timer finished", "status"_attr = s);
            });

            ASSERT_EQ(fut1.getNoThrow().code(), ErrorCodes::CallbackCanceled);
            ASSERT_OK(fut2.getNoThrow());

            reactor->stop();
            shutdown->get();
        });
    }

    void testUseTimerAfterReactorShutdown() {
        runTestWithReactor([](ReactorHandle reactor, Atomic<bool>&, Notification<void>* shutdown) {
            auto timer = reactor->makeTimer();
            auto timer1 = timer->waitUntil(Date_t::now() + Seconds(1));
            ASSERT_OK(std::move(timer1).getNoThrow());

            reactor->stop();
            shutdown->get();

            auto timer2 = timer->waitUntil(Date_t::now() + Seconds(1));
            ASSERT_EQ(std::move(timer2).getNoThrow().code(), ErrorCodes::ShutdownInProgress);
        });
    }

    void testSafeToUseTimerAfterReactorDestruction() {
        // This test doesn't use the runTestWithReactor helper because it needs sole ownership over
        // the reactor to delete it.
        Notification<void> shutdown;
        auto reactor = getTransportLayer()->getReactor(TransportLayer::kNewReactor);
        auto reactorThread = stdx::thread([&] {
            setThreadName(fmt::format("{}-reactor", getTransportLayer()->getNameForLogging()));
            reactor->run();
            reactor->drain();
            shutdown.set();
        });

        auto timer = reactor->makeTimer();

        // Stop, drain, and delete the reactor.
        reactor->stop();
        shutdown.get();
        reactor.reset();

        ASSERT_EQ(reactor, nullptr);

        auto timer1 = timer->waitUntil(Date_t::now() + Seconds(1));
        ASSERT_EQ(std::move(timer1).getNoThrow().code(), ErrorCodes::ShutdownInProgress);

        reactorThread.join();
    }
};

}  // namespace mongo::transport

#undef MONGO_LOGV2_DEFAULT_COMPONENT
