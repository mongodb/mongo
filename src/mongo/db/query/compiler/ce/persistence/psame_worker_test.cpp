// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/ce/persistence/psame_worker.h"

#include "mongo/base/error_codes.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/admission/execution_control/execution_admission_context.h"
#include "mongo/db/client.h"
#include "mongo/db/commands/server_status/server_status_metric.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/query/compiler/ce/sampling/sampling_test_utils.h"
#include "mongo/db/service_context_test_fixture.h"
#include "mongo/db/topology/cluster_role.h"
#include "mongo/stdx/condition_variable.h"
#include "mongo/unittest/tassert_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/fail_point.h"

#include <chrono>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <boost/optional.hpp>

namespace mongo {
namespace {

using ::testing::_;
using ::testing::InSequence;
using ::testing::StrictMock;

class MockTaskExecutor : public PSAMETaskExecutor {
public:
    MOCK_METHOD(Status, run, (OperationContext*, std::unique_ptr<PSAMETask>), (override));
};

class TestTask : public PSAMETask {
public:
    explicit TestTask(std::string_view name) : name(name) {}
    const std::string name;
};

class PSAMEWorkerTest : public ServiceContextTest {
protected:
    void setUp() override {
        ServiceContextTest::setUp();
        auto executor = std::make_unique<StrictMock<MockTaskExecutor>>();
        _executor = executor.get();
        _worker = std::make_unique<PSAMEWorker>(getService(), *_queue, std::move(executor));
    }

    void tearDown() override {
        // Join before destroying service context state.
        _worker.reset();
        ServiceContextTest::tearDown();
    }

    void enqueue(std::string_view name = "Task") {
        ASSERT_TRUE(_queue->tryPush(std::make_unique<TestTask>(name)));
    }

    void wait(std::future<void>& future) {
        const auto status = future.wait_for(std::chrono::seconds(10));
        if (status != std::future_status::ready) {
            _worker->shutdown();
            _worker->join();
        }
        ASSERT_EQ(status, std::future_status::ready);
        future.get();
    }

    OperationId waitUntilIdle(boost::optional<OperationId> previousOperation = boost::none) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (std::chrono::steady_clock::now() < deadline) {
            {
                ServiceContext::LockedClientsCursor cursor(getServiceContext());
                while (auto* client = cursor.next()) {
                    if (client->desc() != "PSAMEWorker") {
                        continue;
                    }
                    ClientLock clientLock(client);
                    auto* opCtx = client->getOperationContext();
                    if (opCtx && opCtx->isWaitingForConditionOrInterrupt() &&
                        (!previousOperation || opCtx->getOpID() != *previousOperation)) {
                        return opCtx->getOpID();
                    }
                }
            }
            std::this_thread::yield();
        }
        _worker->shutdown();
        _worker->join();
        FAIL("Worker did not become idle");
        MONGO_UNREACHABLE;
    }

    void waitUntilStopped() {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (std::chrono::steady_clock::now() < deadline) {
            bool found = false;
            {
                ServiceContext::LockedClientsCursor cursor(getServiceContext());
                while (auto* client = cursor.next()) {
                    found |= client->desc() == "PSAMEWorker";
                }
            }
            if (!found) {
                _worker->join();
                return;
            }
            std::this_thread::yield();
        }
        _worker->shutdown();
        _worker->join();
        FAIL("Worker did not stop");
    }

    ce::ScopedEnablePSAME _psameEnabled;
    std::unique_ptr<PSAMEQueue> _queue = std::make_unique<PSAMEQueue>(10);
    StrictMock<MockTaskExecutor>* _executor = nullptr;
    std::unique_ptr<PSAMEWorker> _worker;
};

TEST_F(PSAMEWorkerTest, DispatchesInOrderOnOneThreadWithFreshBackgroundOperations) {
    std::vector<OperationId> operationIds;
    std::vector<std::thread::id> threads;
    std::promise<void> done;
    auto future = done.get_future();
    const auto callerThread = std::this_thread::get_id();
    {
        InSequence inOrder;
        for (const auto* collection : {"First", "Second"}) {
            EXPECT_CALL(*_executor, run(_, _))
                .WillOnce(
                    [&, collection](OperationContext* opCtx, std::unique_ptr<PSAMETask> task) {
                        ASSERT_EQ(static_cast<const TestTask&>(*task).name, collection);
                        ASSERT_EQ(opCtx->getClient(), Client::getCurrent());
                        ASSERT_EQ(ExecutionAdmissionContext::get(opCtx).getTaskType(),
                                  ExecutionAdmissionContext::TaskType::Background);
                        ASSERT_OK(opCtx->checkForInterruptNoAssert());
                        operationIds.push_back(opCtx->getOpID());
                        threads.push_back(std::this_thread::get_id());
                        if (operationIds.size() == 2) {
                            done.set_value();
                        }
                        return Status::OK();
                    });
            enqueue(collection);
        }
    }
    _worker->start();
    wait(future);
    _worker->shutdown();
    _worker->join();
    ASSERT_EQ(operationIds.size(), 2);
    ASSERT_NE(operationIds[0], operationIds[1]);
    ASSERT_EQ(threads[0], threads[1]);
    ASSERT_NE(threads[0], callerThread);
}

TEST_F(PSAMEWorkerTest, ContinuesAfterReturnedFailureAndThrownException) {
    std::promise<void> done;
    auto future = done.get_future();
    {
        InSequence inOrder;
        EXPECT_CALL(*_executor, run(_, _))
            .WillOnce([](OperationContext*, std::unique_ptr<PSAMETask>) -> Status {
                return Status(ErrorCodes::OperationFailed, "failed task");
            });
        EXPECT_CALL(*_executor, run(_, _))
            .WillOnce([](OperationContext*, std::unique_ptr<PSAMETask>) -> Status {
                uasserted(ErrorCodes::NamespaceNotFound, "dropped collection");
            });
        EXPECT_CALL(*_executor, run(_, _))
            .WillOnce([&](OperationContext*, std::unique_ptr<PSAMETask>) {
                done.set_value();
                return Status::OK();
            });
    }
    enqueue();
    enqueue();
    enqueue();
    unittest::LogCaptureGuard logs;
    _worker->start();
    wait(future);
    _worker->shutdown();
    _worker->join();
    logs.stop();
    ASSERT_EQ(logs.countBSONContainingSubset(BSON("id" << 13542004)), 2);
}

TEST_F(PSAMEWorkerTest, CancellationInterruptsActiveTaskAndAllowsNextTask) {
    std::promise<void> started;
    auto startedFuture = started.get_future();
    std::promise<void> done;
    auto doneFuture = done.get_future();
    {
        InSequence inOrder;
        EXPECT_CALL(*_executor, run(_, _))
            .WillOnce([&](OperationContext* opCtx, std::unique_ptr<PSAMETask>) -> Status {
                std::mutex mutex;
                stdx::condition_variable cv;
                std::unique_lock lk(mutex);
                started.set_value();
                opCtx->waitForConditionOrInterrupt(cv, lk, [] { return false; });
                MONGO_UNREACHABLE;
            });
        EXPECT_CALL(*_executor, run(_, _))
            .WillOnce([&](OperationContext* opCtx, std::unique_ptr<PSAMETask>) {
                ASSERT_OK(opCtx->checkForInterruptNoAssert());
                done.set_value();
                return Status::OK();
            });
    }
    enqueue();
    enqueue();
    _worker->start();
    wait(startedFuture);
    _worker->cancelCurrentTask();
    wait(doneFuture);
    _worker->shutdown();
    _worker->join();
}

TEST_F(PSAMEWorkerTest, ReportsLivenessAndPrimaryRoleUntilWorkerExits) {
    auto assertState = [](bool running, bool primary) {
        BSONObjBuilder builder;
        globalMetricTreeSet()[ClusterRole::None].appendTo(builder);
        const auto status = builder.obj();
        const auto metrics = status.getObjectField("metrics")
                                 .getObjectField("persistentStats")
                                 .getObjectField("PSAME");
        ASSERT_EQ(metrics["isRunning"].numberLong(), running);
        ASSERT_EQ(metrics["isPrimary"].numberLong(), primary);
    };

    _worker->setRunnable(false);
    assertState(false, false);
    _worker->start();
    waitUntilIdle();
    assertState(true, false);

    _worker->setRunnable(true);
    assertState(true, true);

    _worker->setRunnable(false);
    assertState(true, false);

    // A paused worker waits for a role change, not for the queue to close.
    _worker->setRunnable(true);
    _queue->close();
    waitUntilStopped();
    assertState(false, false);
    _worker->setRunnable(true);
    assertState(false, false);
}

TEST_F(PSAMEWorkerTest, KilledClientStopsWorker) {
    std::promise<void> killed;
    auto future = killed.get_future();
    EXPECT_CALL(*_executor, run(_, _))
        .WillOnce([&](OperationContext* opCtx, std::unique_ptr<PSAMETask>) -> Status {
            opCtx->getClient()->setKilled();
            killed.set_value();
            opCtx->checkForInterrupt();
            MONGO_UNREACHABLE;
        });
    enqueue();
    // Pending work must not run after the client is killed.
    enqueue();
    _worker->start();
    wait(future);
    waitUntilStopped();
}

TEST_F(PSAMEWorkerTest, GlobalShutdownStopsIdleWorker) {
    _worker->start();
    waitUntilIdle();
    getServiceContext()->setKillAllOperations();
    waitUntilStopped();
    getServiceContext()->unsetKillAllOperations();
}

TEST_F(PSAMEWorkerTest, CancellationAfterDequeueSkipsDispatchAndAllowsNextTask) {
    std::promise<void> done;
    auto future = done.get_future();
    EXPECT_CALL(*_executor, run(_, _))
        .WillOnce([&](OperationContext*, std::unique_ptr<PSAMETask> task) {
            ASSERT_EQ(static_cast<const TestTask&>(*task).name, "Next");
            done.set_value();
            return Status::OK();
        });
    enqueue("Cancelled");
    {
        FailPointEnableBlock hang("hangPSAMEWorkerBeforeDispatch");
        _worker->start();
        auto opCtx = makeOperationContext();
        opCtx->setDeadlineAfterNowBy(Seconds(10), ErrorCodes::ExceededTimeLimit);
        hang.wait(opCtx.get());
        _worker->cancelCurrentTask();
    }
    enqueue("Next");
    wait(future);
    _worker->shutdown();
    _worker->join();
}

TEST_F(PSAMEWorkerTest, ShutdownAfterDequeueSkipsDispatch) {
    enqueue();
    {
        FailPointEnableBlock hang("hangPSAMEWorkerBeforeDispatch");
        _worker->start();
        auto opCtx = makeOperationContext();
        opCtx->setDeadlineAfterNowBy(Seconds(10), ErrorCodes::ExceededTimeLimit);
        hang.wait(opCtx.get());
        _worker->shutdown();
    }
    _worker->join();
}

TEST_F(PSAMEWorkerTest, ShutdownInterruptsActiveTaskAndDiscardsPendingWork) {
    std::promise<void> started;
    auto future = started.get_future();
    EXPECT_CALL(*_executor, run(_, _))
        .WillOnce([&](OperationContext* opCtx, std::unique_ptr<PSAMETask>) -> Status {
            std::mutex mutex;
            stdx::condition_variable cv;
            std::unique_lock lk(mutex);
            started.set_value();
            opCtx->waitForConditionOrInterrupt(cv, lk, [] { return false; });
            MONGO_UNREACHABLE;
        });
    enqueue();
    enqueue();
    _worker->start();
    wait(future);
    _worker->shutdown();
    _worker->join();
    ASSERT_FALSE(_queue->tryPush(std::make_unique<PSAMETask>()));
}

TEST_F(PSAMEWorkerTest, ShutdownAndJoinAreIdempotentWithNoTasks) {
    _worker->start();
    waitUntilIdle();
    _worker->shutdown();
    _worker->shutdown();
    _worker->join();
    _worker->join();
}

TEST_F(PSAMEWorkerTest, CancellationWakesDequeueAndWorkerAcceptsNewWork) {
    std::promise<void> done;
    auto future = done.get_future();
    EXPECT_CALL(*_executor, run(_, _))
        .WillOnce([&](OperationContext* opCtx, std::unique_ptr<PSAMETask>) {
            ASSERT_OK(opCtx->checkForInterruptNoAssert());
            done.set_value();
            return Status::OK();
        });
    _worker->start();
    const auto waitingOperation = waitUntilIdle();
    _worker->cancelCurrentTask();
    waitUntilIdle(waitingOperation);
    enqueue();
    wait(future);
    _worker->shutdown();
    _worker->join();
}

TEST_F(PSAMEWorkerTest, ClosedQueueStopsWorker) {
    _queue->close();
    _worker->start();
    _worker->join();
}

TEST_F(PSAMEWorkerTest, CanShutDownWithoutStarting) {
    enqueue();
    _worker->shutdown();
    _worker->join();
}

TEST_F(PSAMEWorkerTest, DestructorCancelsAndJoins) {
    _worker->start();
    _worker.reset();
}

TEST_F(PSAMEWorkerTest, DestructorClosesBorrowedQueue) {
    _worker->start();
    waitUntilIdle();
    _worker.reset();
    ASSERT_FALSE(_queue->tryPush(std::make_unique<PSAMETask>()));
}

TEST_F(PSAMEWorkerTest, RejectsStartingTwice) {
    _worker->start();
    ASSERT_TASSERT_CODE(_worker->start(), 13542007);
}

TEST_F(PSAMEWorkerTest, RejectsStartingAfterShutdown) {
    _worker->shutdown();
    ASSERT_TASSERT_CODE(_worker->start(), 13542007);
}

}  // namespace
}  // namespace mongo
