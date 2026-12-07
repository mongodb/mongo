// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/ce/persistence/psame_queue.h"

#include "mongo/base/error_codes.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/client.h"
#include "mongo/db/commands/server_status/server_status_metric.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/service_context_test_fixture.h"
#include "mongo/db/topology/cluster_role.h"
#include "mongo/unittest/tassert_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/scopeguard.h"

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace mongo {
namespace {

class TestTask final : public PSAMETask {
public:
    explicit TestTask(int value) : value(value) {}

    const int value;
};

std::unique_ptr<PSAMETask> makeTask(int value = 0) {
    return std::make_unique<TestTask>(value);
}

long long queueDepthMetric() {
    BSONObjBuilder builder;
    globalMetricTreeSet()[ClusterRole::None].appendTo(builder);
    return builder.obj()
        .getObjectField("metrics")
        .getObjectField("persistentStats")
        .getObjectField("PSAME")["queueDepth"]
        .numberLong();
}

TEST(PSAMEQueueTest, RejectsZeroCapacity) {
    ASSERT_TASSERT_CODE(PSAMEQueue(0), 13542000);
}

TEST(PSAMEQueueTest, TryPushRejectsNullTask) {
    PSAMEQueue queue(1);
    ASSERT_TASSERT_CODE(queue.tryPush(nullptr), 13542001);
}

TEST(PSAMEQueueTest, PopRejectsNullInterruptible) {
    PSAMEQueue queue(1);
    ASSERT_TASSERT_CODE(queue.pop(nullptr), 13542002);
}

TEST(PSAMEQueueTest, SchedulesTasksInFIFOOrder) {
    PSAMEQueue queue(2);
    auto first = makeTask(1);
    auto second = makeTask(2);
    const auto* firstPtr = first.get();
    const auto* secondPtr = second.get();

    ASSERT_TRUE(queue.tryPush(std::move(first)));
    ASSERT_TRUE(queue.tryPush(std::move(second)));
    ASSERT_FALSE(first);
    ASSERT_FALSE(second);
    ASSERT_EQ(queue.pop(Interruptible::notInterruptible()).get(), firstPtr);
    ASSERT_EQ(queue.pop(Interruptible::notInterruptible()).get(), secondPtr);
}

TEST(PSAMEQueueTest, FullQueueRejectsAndAcceptsAfterPop) {
    PSAMEQueue queue(1);
    ASSERT_TRUE(queue.tryPush(makeTask(1)));
    ASSERT_FALSE(queue.tryPush(makeTask(2)));

    ASSERT_EQ(static_cast<TestTask&>(*queue.pop(Interruptible::notInterruptible())).value, 1);
    ASSERT_TRUE(queue.tryPush(makeTask(3)));
    ASSERT_EQ(static_cast<TestTask&>(*queue.pop(Interruptible::notInterruptible())).value, 3);
}

TEST(PSAMEQueueTest, ReportsHowManyTasksAreWaitingInServerStatus) {
    const long long queueDepthBefore = queueDepthMetric();
    PSAMEQueue queue(2);

    ASSERT_TRUE(queue.tryPush(makeTask(1)));
    ASSERT_TRUE(queue.tryPush(makeTask(2)));
    ASSERT_FALSE(queue.tryPush(makeTask(3)));
    ASSERT_EQ(queueDepthMetric(), queueDepthBefore + 2);

    queue.pop(Interruptible::notInterruptible());
    queue.pop(Interruptible::notInterruptible());
    ASSERT_EQ(queueDepthMetric(), queueDepthBefore);
}

TEST(PSAMEQueueTest, CloseIsIdempotentAndRejectsPushAndPop) {
    PSAMEQueue queue(2);
    ASSERT_TRUE(queue.tryPush(makeTask(1)));
    queue.close();
    queue.close();

    ASSERT_FALSE(queue.tryPush(makeTask(2)));
    ASSERT_THROWS_CODE(queue.pop(Interruptible::notInterruptible()),
                       DBException,
                       ErrorCodes::ProducerConsumerQueueEndClosed);
}

TEST(PSAMEQueueTest, MultipleProducersDeliverEveryTaskOnceInProducerOrder) {
    constexpr int kProducers = 4;
    constexpr int kTasksPerProducer = 100;
    PSAMEQueue queue(kProducers * kTasksPerProducer);
    std::atomic<int> rejected{0};
    std::vector<std::future<void>> producers;
    for (int producer = 0; producer < kProducers; ++producer) {
        producers.push_back(std::async(std::launch::async, [&, producer] {
            for (int task = 0; task < kTasksPerProducer; ++task) {
                if (!queue.tryPush(makeTask(producer * kTasksPerProducer + task))) {
                    ++rejected;
                }
            }
        }));
    }

    std::vector<int> next(kProducers, 0);
    // Wait for producers before popping so a failed enqueue cannot leave the test blocked.
    for (auto& producer : producers) {
        producer.get();
    }
    ASSERT_EQ(rejected.load(), 0);
    for (int i = 0; i < kProducers * kTasksPerProducer; ++i) {
        const auto task = queue.pop(Interruptible::notInterruptible());
        const int value = static_cast<const TestTask&>(*task).value;
        const int producer = value / kTasksPerProducer;
        ASSERT_EQ(value % kTasksPerProducer, next[producer]++);
    }
    for (const int count : next) {
        ASSERT_EQ(count, kTasksPerProducer);
    }
}

class PSAMEQueueInterruptTest : public ServiceContextTest {
protected:
    template <typename Callback>
    void testBlockedPop(Callback wake, ErrorCodes::Error expected) {
        PSAMEQueue queue(1);
        auto client = getService()->makeClient("PSAMEQueueConsumer");
        auto opCtx = client->makeOperationContext();
        auto result = std::async(std::launch::async, [&] {
            try {
                queue.pop(opCtx.get());
                return ErrorCodes::OK;
            } catch (const DBException& ex) {
                return ex.code();
            }
        });
        // Closing on scope is needed to avoid a failed assertion from hanging the test on a
        // consumer still blocked in pop().
        ScopeGuard close([&] { queue.close(); });

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!opCtx->isWaitingForConditionOrInterrupt() &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::yield();
        }
        ASSERT_TRUE(opCtx->isWaitingForConditionOrInterrupt());
        wake(queue, opCtx.get());
        ASSERT_EQ(result.wait_for(std::chrono::seconds(10)), std::future_status::ready);
        ASSERT_EQ(result.get(), expected);
    }
};

TEST_F(PSAMEQueueInterruptTest, CloseWakesBlockedConsumer) {
    testBlockedPop([](PSAMEQueue& queue, OperationContext*) { queue.close(); },
                   ErrorCodes::ProducerConsumerQueueEndClosed);
}

TEST_F(PSAMEQueueInterruptTest, PushWakesBlockedConsumer) {
    testBlockedPop(
        [](PSAMEQueue& queue, OperationContext*) { ASSERT_TRUE(queue.tryPush(makeTask())); },
        ErrorCodes::OK);
}

TEST_F(PSAMEQueueInterruptTest, PopObservesInterruption) {
    testBlockedPop(
        [](PSAMEQueue&, OperationContext* opCtx) {
            std::lock_guard<Client> lk(*opCtx->getClient());
            opCtx->markKilled(ErrorCodes::Interrupted);
        },
        ErrorCodes::Interrupted);
}

using PSAMEServiceQueueTest = ServiceContextTest;

TEST_F(PSAMEServiceQueueTest, EveryLookupReturnsTheSameQueue) {
    PSAMEQueue& queue = PSAMEQueue::get(getServiceContext());
    ASSERT_EQ(&PSAMEQueue::get(getServiceContext()), &queue);

    // A task pushed through one lookup is popped through another.
    ASSERT_TRUE(queue.tryPush(makeTask(7)));
    const auto task = PSAMEQueue::get(getServiceContext()).pop(Interruptible::notInterruptible());
    ASSERT_EQ(static_cast<const TestTask&>(*task).value, 7);
}

TEST_F(PSAMEServiceQueueTest, HoldsServiceQueueCapacityTasks) {
    PSAMEQueue& queue = PSAMEQueue::get(getServiceContext());
    for (size_t i = 0; i < PSAMEQueue::kServiceQueueCapacity; ++i) {
        ASSERT_TRUE(queue.tryPush(makeTask(static_cast<int>(i))));
    }
    ASSERT_FALSE(queue.tryPush(makeTask(-1)));
}

}  // namespace
}  // namespace mongo
