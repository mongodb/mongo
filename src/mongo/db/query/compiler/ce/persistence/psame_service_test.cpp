// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/ce/persistence/psame_service.h"

#include "mongo/base/error_codes.h"
#include "mongo/db/query/compiler/ce/sampling/sampling_test_utils.h"
#include "mongo/db/repl/replication_coordinator_mock.h"
#include "mongo/db/server_options.h"
#include "mongo/db/service_context_test_fixture.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/tassert_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/version/releases.h"

#include <chrono>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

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

class PSAMEServiceTest : public ServiceContextTest {
protected:
    struct BlockingTask {
        std::future<void> started;
        std::future<void> cancelled;
    };

    void setUp() override {
        ServiceContextTest::setUp();
        // (Generic FCV reference): Dispatch checks the FCV-gated persistent-stats flag.
        serverGlobalParams.mutableFCV.setVersion(multiversion::GenericFCV::kLatest);
        setReplication(false);
        auto executor = std::make_unique<StrictMock<MockTaskExecutor>>();
        _executor = executor.get();
        auto worker = std::make_unique<PSAMEWorker>(
            getService(), PSAMEQueue::get(getServiceContext()), std::move(executor), false);
        _service = std::make_unique<PSAMEService>(std::move(worker));
        _opCtx = makeOperationContext();
    }

    void tearDown() override {
        _service.reset();
        _opCtx.reset();
        ServiceContextTest::tearDown();
    }

    void setReplication(bool replicaSet) {
        repl::ReplSettings settings;
        if (replicaSet) {
            settings.setReplSetString("rs/localhost:27017");
        }
        repl::ReplicationCoordinator::set(
            getServiceContext(),
            std::make_unique<repl::ReplicationCoordinatorMock>(getServiceContext(), settings));
    }

    void startAsSecondary() {
        setReplication(true);
        _service->onStartup(_opCtx.get());
    }

    void stepUp() {
        _service->onStepUpComplete(_opCtx.get(), ++_term);
    }

    void startAsPrimary() {
        startAsSecondary();
        stepUp();
    }

    void enqueueTask(std::string_view name = "Task") {
        ASSERT_TRUE(PSAMEQueue::get(getServiceContext()).tryPush(std::make_unique<TestTask>(name)));
        ++_tasksEnqueued;
    }

    std::future<void> expectTaskExecution(std::string_view name = "Task") {
        auto done = std::make_shared<std::promise<void>>();
        auto future = done->get_future();
        EXPECT_CALL(*_executor, run(_, _))
            .WillOnce([done, name = std::string(name)](OperationContext* opCtx,
                                                       std::unique_ptr<PSAMETask> task) {
                ASSERT_OK(opCtx->checkForInterruptNoAssert());
                ASSERT_EQ(static_cast<const TestTask&>(*task).name, name);
                done->set_value();
                return Status::OK();
            });
        return future;
    }

    BlockingTask expectTaskToBlockUntilCancelled() {
        auto started = std::make_shared<std::promise<void>>();
        auto cancelled = std::make_shared<std::promise<void>>();
        BlockingTask task{started->get_future(), cancelled->get_future()};
        EXPECT_CALL(*_executor, run(_, _))
            .WillOnce([started, cancelled](OperationContext* opCtx,
                                           std::unique_ptr<PSAMETask>) -> Status {
                std::mutex mutex;
                stdx::condition_variable cv;
                std::unique_lock lk(mutex);
                started->set_value();
                try {
                    opCtx->waitForConditionOrInterrupt(cv, lk, [] { return false; });
                } catch (const DBException& ex) {
                    ASSERT_TRUE(ErrorCodes::isInterruption(ex.code()));
                    cancelled->set_value();
                    throw;
                }
                ADD_FAILURE() << "Task wait returned without cancellation";
                return Status(ErrorCodes::OperationFailed,
                              "Task wait returned without cancellation");
            });
        return task;
    }

    void wait(std::future<void>& future) {
        const auto status = future.wait_for(std::chrono::seconds(10));
        if (status != std::future_status::ready) {
            _service->onShutdown();
        }
        ASSERT_EQ(status, std::future_status::ready);
        future.get();
    }

    void waitForFailPoint(FailPointEnableBlock& failPoint, int timesEntered = 1) {
        _opCtx->runWithDeadline(Date_t::now() + Seconds(10), ErrorCodes::ExceededTimeLimit, [&] {
            failPoint.wait(_opCtx.get(), timesEntered);
        });
    }

    void assertQueueClosed() {
        // First ensure that rejection cannot be due to a full queue.
        ASSERT_LT(_tasksEnqueued, PSAMEQueue::kServiceQueueCapacity);
        ASSERT_FALSE(
            PSAMEQueue::get(getServiceContext()).tryPush(std::make_unique<TestTask>("Task")));
    }

    ce::ScopedEnablePSAME _psameEnabled;
    ServiceContext::UniqueOperationContext _opCtx;
    StrictMock<MockTaskExecutor>* _executor = nullptr;
    std::unique_ptr<PSAMEService> _service;
    size_t _tasksEnqueued = 0;
    long long _term = 0;
};

TEST_F(PSAMEServiceTest, RuntimeFlagTogglesControlDispatch) {
    FailPointEnableBlock skipped("psameWorkerSkippedDisabledTask");
    {
        unittest::ServerParameterGuard disabled("featureFlagPSAME", false);
        _service->onStartup(_opCtx.get());
        enqueueTask("InitiallyDisabled");
        waitForFailPoint(skipped);
    }

    auto done = expectTaskExecution("Enabled");
    enqueueTask("Enabled");
    wait(done);

    {
        unittest::ServerParameterGuard disabled("featureFlagPSAME", false);
        enqueueTask("DisabledAgain");
        waitForFailPoint(skipped, 2);
    }
    _service->onShutdown();
}

TEST_F(PSAMEServiceTest, AutomationConfigurationControlsDispatch) {
    FailPointEnableBlock skipped("psameWorkerSkippedDisabledTask");
    {
        ce::ScopedEnablePSAME disabled{/*automationEnabled=*/false};
        _service->onStartup(_opCtx.get());
        enqueueTask("Disabled");
        waitForFailPoint(skipped);
    }

    auto done = expectTaskExecution("Enabled");
    enqueueTask("Enabled");
    wait(done);
}

TEST_F(PSAMEServiceTest, PersistentStatsFlagControlsDispatch) {
    FailPointEnableBlock skipped("psameWorkerSkippedDisabledTask");
    _service->onStartup(_opCtx.get());
    {
        unittest::ServerParameterGuard disabled("featureFlagPersistentStats", false);
        enqueueTask("Disabled");
        waitForFailPoint(skipped);
    }

    auto done = expectTaskExecution("Enabled");
    enqueueTask("Enabled");
    wait(done);
}

TEST_F(PSAMEServiceTest, StandaloneStartsWithoutStepUpAndStartupIsIdempotent) {
    _service->onStartup(_opCtx.get());
    _service->onStartup(_opCtx.get());

    auto done = expectTaskExecution();
    enqueueTask();
    wait(done);
}

TEST_F(PSAMEServiceTest, SecondaryDoesNotDispatchQueuedTasks) {
    FailPointEnableBlock waiting("psameWorkerWaitingForRunnable");
    enqueueTask();
    startAsSecondary();
    waitForFailPoint(waiting);
    _service->onShutdown();
}

TEST_F(PSAMEServiceTest, StepUpAllowsQueuedTasksToExecute) {
    FailPointEnableBlock waiting("psameWorkerWaitingForRunnable");
    startAsSecondary();
    auto done = expectTaskExecution();
    enqueueTask();
    waitForFailPoint(waiting);

    stepUp();
    wait(done);
}

TEST_F(PSAMEServiceTest, RollbackCancelsActiveWorkAndStepUpResumesSameWorker) {
    startAsPrimary();
    InSequence order;
    auto active = expectTaskToBlockUntilCancelled();
    auto done = expectTaskExecution();
    enqueueTask();
    wait(active.started);

    FailPointEnableBlock waiting("psameWorkerWaitingForRunnable");
    _service->onRollbackBegin();
    wait(active.cancelled);
    enqueueTask();
    waitForFailPoint(waiting);
    stepUp();
    wait(done);
}

TEST_F(PSAMEServiceTest, StepDownAfterDequeueCancelsTask) {
    startAsSecondary();
    auto done = expectTaskExecution("Next");
    enqueueTask("Cancelled");
    {
        FailPointEnableBlock hang("hangPSAMEWorkerBeforeDispatch");
        stepUp();
        waitForFailPoint(hang);
        _service->onStepDown();
    }

    enqueueTask("Next");
    stepUp();
    wait(done);
}

TEST_F(PSAMEServiceTest, BecomingArbiterCancelsActiveWork) {
    startAsPrimary();
    auto active = expectTaskToBlockUntilCancelled();
    enqueueTask();
    wait(active.started);

    _service->onBecomeArbiter();
    wait(active.cancelled);
}

TEST_F(PSAMEServiceTest, ShutdownWakesPausedWorker) {
    FailPointEnableBlock waiting("psameWorkerWaitingForRunnable");
    startAsSecondary();
    waitForFailPoint(waiting);

    _service->onShutdown();
    assertQueueClosed();
}

TEST_F(PSAMEServiceTest, ShutdownInterruptsWorkerPausedBeforeDequeue) {
    FailPointEnableBlock paused("hangPSAMEWorkerBeforeDequeue");
    _service->onStartup(_opCtx.get());
    waitForFailPoint(paused);

    // Keep the failpoint enabled: shutdown must interrupt the wait before joining the worker.
    _service->onShutdown();
    assertQueueClosed();
}

TEST_F(PSAMEServiceTest, ShutdownIsIdempotentAndReplicationCallbacksAfterShutdownAreIgnored) {
    startAsSecondary();
    // mongod explicitly stops PSAME before shutting down replication.
    _service->onShutdown();
    // Replication may deliver a step-down notification after PSAME has stopped.
    _service->onStepDown();
    // Replica-set-aware service shutdown may stop PSAME a second time.
    _service->onShutdown();
    // A late step-up notification must not restart the worker.
    stepUp();

    assertQueueClosed();
}

TEST_F(PSAMEServiceTest, ShutdownCancelsActiveWorkAndClosesQueue) {
    _service->onStartup(_opCtx.get());
    auto active = expectTaskToBlockUntilCancelled();
    enqueueTask();
    enqueueTask("Pending");
    wait(active.started);

    _service->onShutdown();
    wait(active.cancelled);
    assertQueueClosed();
}

TEST_F(PSAMEServiceTest, StepUpBeforeStartupIsRejected) {
    ASSERT_TASSERT_CODE(stepUp(), 13542008);
}

TEST_F(PSAMEServiceTest, ShutdownBeforeStartupPreventsWorkerStart) {
    _service->onShutdown();
    _service->onStartup(_opCtx.get());
    assertQueueClosed();
}

TEST_F(PSAMEServiceTest, ConstructorRejectsMissingWorker) {
    ASSERT_TASSERT_CODE(PSAMEService(nullptr), 13542009);
}

TEST_F(PSAMEServiceTest, DecoratedServiceIsSingletonAndHandlesLifecycleNotifications) {
    auto* service = PSAMEService::get(getServiceContext());
    ASSERT_EQ(service, PSAMEService::get(getServiceContext()));
    service->onStartup(_opCtx.get());
    service->onStepUpComplete(_opCtx.get(), 1);
    service->onStepDown();
    service->onShutdown();
    assertQueueClosed();
}

TEST_F(PSAMEServiceTest, ContextDestructionStopsDecoratedWorker) {
    auto context = ServiceContext::make();
    {
        auto client = context->getService()->makeClient("PSAMEServiceStartupTest");
        auto opCtx = client->makeOperationContext();
        PSAMEService::get(context.get())->onStartup(opCtx.get());
    }
    context.reset();
}

TEST_F(PSAMEServiceTest, ContextDestructionHandlesUnstartedDecoratedWorker) {
    auto context = ServiceContext::make();
    ASSERT_NE(PSAMEService::get(context.get()), nullptr);
    context.reset();
}

}  // namespace
}  // namespace mongo
