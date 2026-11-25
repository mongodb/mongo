// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/admission/execution_control/ticketing_system.h"

#include "mongo/db/admission/execution_control/execution_admission_context.h"
#include "mongo/db/admission/execution_control/execution_control_heuristic_parameters_gen.h"
#include "mongo/db/admission/execution_control/execution_control_parameters_gen.h"
#include "mongo/db/admission/ticketing/admission_context.h"
#include "mongo/db/admission/ticketing/ticketholder.h"
#include "mongo/db/service_context_test_fixture.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/mock_periodic_runner.h"
#include "mongo/util/tick_source_mock.h"

#include <memory>
#include <utility>

namespace mongo::admission::execution_control {
namespace {

using OperationType = execution_control::OperationType;

class TicketingSystemTestBase : public ServiceContextTest {
protected:
    static constexpr int kTickets = 10;

    std::unique_ptr<ScopedGlobalServiceContextForTest> makeScopedServiceContext() override {
        return std::make_unique<ScopedGlobalServiceContextForTest>(ServiceContext::make(
            nullptr, nullptr, std::make_unique<TickSourceMock<Microseconds>>()));
    }

    void setUp() override {
        ServiceContextTest::setUp();
        _svcCtx = getServiceContext();
        _svcCtx->setPeriodicRunner(std::make_unique<MockPeriodicRunner>());
        _installTicketingSystem();
    }

    ~TicketingSystemTestBase() override {
        TicketingSystem::use(_svcCtx, nullptr);
    }

    TicketingSystem* ticketingSystem() {
        return TicketingSystem::get(_svcCtx);
    }

    std::pair<ServiceContext::UniqueClient, ServiceContext::UniqueOperationContext>
    makeClientAndOpCtx() {
        auto client = _svcCtx->getService()->makeClient("");
        auto opCtx = client->makeOperationContext();
        return {std::move(client), std::move(opCtx)};
    }

    void enableDeprioritization(bool gate, bool heuristic, bool backgroundTasks) {
        auto* ts = ticketingSystem();
        ASSERT_OK(ts->setHeuristicDeprioritization(heuristic));
        ASSERT_OK(ts->setBackgroundTasksDeprioritization(backgroundTasks));
        ASSERT_OK(ts->setDeprioritizationGate(gate));
    }

    void assertOnlyHolderUsed(TicketHolder* expected) {
        TicketHolder* holders[] = {_normalRead, _normalWrite, _lowRead, _lowWrite};
        for (auto* h : holders) {
            if (h == expected) {
                ASSERT_EQ(h->used(), 1) << "Expected holder should have 1 ticket used";
            } else {
                ASSERT_EQ(h->used(), 0) << "Non-target holder should have 0 tickets used";
            }
        }
    }

    void assertOnlyHolderUsedExempt(TicketHolder* expected) {
        TicketHolder* holders[] = {_normalRead, _normalWrite, _lowRead, _lowWrite};
        for (auto* h : holders) {
            BSONObjBuilder b;
            h->appendExemptStats(b);
            auto started = b.obj().getField("startedProcessing").Long();
            if (h == expected) {
                ASSERT_EQ(started, 1) << "Expected holder should have 1 exempt ticket issued";
            } else {
                ASSERT_EQ(started, 0) << "Non-target holder should have 0 exempt tickets issued";
            }
        }
    }

    /**
     * The callback the ticket holders report ticket releases to. None by default; fixtures that
     * test release accounting override this.
     */
    virtual TicketHolder::ReleaseCallback releaseCallback() const {
        return nullptr;
    }

    // Assigned in setUp(): a default member initializer would run before the
    // ServiceContext exists on the deferred-setup path.
    ServiceContext* _svcCtx = nullptr;
    TicketHolder* _normalRead = nullptr;
    TicketHolder* _normalWrite = nullptr;
    TicketHolder* _lowRead = nullptr;
    TicketHolder* _lowWrite = nullptr;

private:
    void _installTicketingSystem() {
        auto makeHolder = [&] {
            return std::make_unique<TicketHolder>(_svcCtx,
                                                  kTickets,
                                                  /*trackPeakUsed=*/false,
                                                  TicketHolder::kDefaultMaxQueueDepth,
                                                  /*delinquentCallback=*/nullptr,
                                                  /*acquisitionCallback=*/nullptr,
                                                  /*waitedAcquisitionCallback=*/nullptr,
                                                  releaseCallback());
        };
        auto normalRead = makeHolder();
        auto normalWrite = makeHolder();
        auto lowRead = makeHolder();
        auto lowWrite = makeHolder();

        _normalRead = normalRead.get();
        _normalWrite = normalWrite.get();
        _lowRead = lowRead.get();
        _lowWrite = lowWrite.get();

        TicketingSystem::RWTicketHolder normal{std::move(normalRead), std::move(normalWrite)};
        TicketingSystem::RWTicketHolder low{std::move(lowRead), std::move(lowWrite)};

        TicketingSystem::use(
            _svcCtx,
            std::make_unique<TicketingSystem>(
                _svcCtx,
                std::move(normal),
                std::move(low),
                ExecutionControlConcurrencyAdjustmentAlgorithmEnum::kFixedConcurrentTransactions));
    }
};

class TicketingSystemTest : public TicketingSystemTestBase,
                            public testing::WithParamInterface<OperationType> {
protected:
    OperationType opType() const {
        return GetParam();
    }

    TicketHolder* normalHolder() const {
        return opType() == OperationType::kRead ? _normalRead : _normalWrite;
    }

    TicketHolder* lowHolder() const {
        return opType() == OperationType::kRead ? _lowRead : _lowWrite;
    }
};

INSTANTIATE_TEST_SUITE_P(ReadAndWrite,
                         TicketingSystemTest,
                         testing::Values(OperationType::kRead, OperationType::kWrite));

TEST_P(TicketingSystemTest, NormalPriorityUsesCorrectPool) {
    auto [client, opCtx] = makeClientAndOpCtx();

    auto ticket = ticketingSystem()->waitForTicketUntil(opCtx.get(), opType(), Date_t::max());
    ASSERT(ticket.has_value());

    assertOnlyHolderUsed(normalHolder());
}

TEST_P(TicketingSystemTest, LowPriorityFallsBackToNormalPoolWhenPrioritizationDisabled) {
    auto [client, opCtx] = makeClientAndOpCtx();

    ScopedAdmissionPriority<ExecutionAdmissionContext> lowPriority(
        opCtx.get(), AdmissionContext::Priority::kLow);

    auto ticket = ticketingSystem()->waitForTicketUntil(opCtx.get(), opType(), Date_t::max());
    ASSERT(ticket.has_value());

    assertOnlyHolderUsed(normalHolder());
}

TEST_P(TicketingSystemTest, LowPriorityUsesLowPoolWhenPrioritizationEnabled) {
    enableDeprioritization(/*gate=*/true, /*heuristic=*/true, /*backgroundTasks=*/false);
    auto [client, opCtx] = makeClientAndOpCtx();

    ScopedAdmissionPriority<ExecutionAdmissionContext> lowPriority(
        opCtx.get(), AdmissionContext::Priority::kLow);

    auto ticket = ticketingSystem()->waitForTicketUntil(opCtx.get(), opType(), Date_t::max());
    ASSERT(ticket.has_value());

    assertOnlyHolderUsed(lowHolder());
}

TEST_P(TicketingSystemTest, ExemptPriorityAlwaysUsesNormalPool) {
    enableDeprioritization(/*gate=*/true, /*heuristic=*/true, /*backgroundTasks=*/false);
    auto [client, opCtx] = makeClientAndOpCtx();

    ScopedAdmissionPriority<ExecutionAdmissionContext> exemptPriority(
        opCtx.get(), AdmissionContext::Priority::kExempt);
    ExecutionAdmissionContext::get(opCtx.get()).setAdmissionsExceedingYieldPeriod_forTest(100);

    auto ticket = ticketingSystem()->waitForTicketUntil(opCtx.get(), opType(), Date_t::max());
    ASSERT(ticket.has_value());

    // Exempt priority bypasses the semaphore, so used() won't reflect the acquisition.
    // Verify via exempt stats that the ticket was issued by the correct normal holder.
    assertOnlyHolderUsedExempt(normalHolder());
}

TEST_P(TicketingSystemTest, HeuristicDeprioritizesManyAdmissionsExceedingYieldPeriodToLowPool) {
    enableDeprioritization(/*gate=*/true, /*heuristic=*/true, /*backgroundTasks=*/false);
    auto [client, opCtx] = makeClientAndOpCtx();

    const auto threshold = gHeuristicNumAdmissionsDeprioritizeThreshold.load();
    ExecutionAdmissionContext::get(opCtx.get())
        .setAdmissionsExceedingYieldPeriod_forTest(threshold);

    auto ticket = ticketingSystem()->waitForTicketUntil(opCtx.get(), opType(), Date_t::max());
    ASSERT(ticket.has_value());

    assertOnlyHolderUsed(lowHolder());
}

TEST_P(TicketingSystemTest, HeuristicDoesNotDeprioritizeBelowThreshold) {
    enableDeprioritization(/*gate=*/true, /*heuristic=*/true, /*backgroundTasks=*/false);
    auto [client, opCtx] = makeClientAndOpCtx();

    const auto threshold = gHeuristicNumAdmissionsDeprioritizeThreshold.load();
    ExecutionAdmissionContext::get(opCtx.get())
        .setAdmissionsExceedingYieldPeriod_forTest(threshold - 1);

    auto ticket = ticketingSystem()->waitForTicketUntil(opCtx.get(), opType(), Date_t::max());
    ASSERT(ticket.has_value());

    assertOnlyHolderUsed(normalHolder());
}

TEST_P(TicketingSystemTest,
       HeuristicDisabledDoesNotDeprioritizeManyAdmissionsExceedingYieldPeriod) {
    // backgroundTasks on so usesPrioritization() = true, but heuristic off.
    enableDeprioritization(/*gate=*/true, /*heuristic=*/false, /*backgroundTasks=*/true);
    auto [client, opCtx] = makeClientAndOpCtx();

    ExecutionAdmissionContext::get(opCtx.get()).setAdmissionsExceedingYieldPeriod_forTest(100);

    auto ticket = ticketingSystem()->waitForTicketUntil(opCtx.get(), opType(), Date_t::max());
    ASSERT(ticket.has_value());

    assertOnlyHolderUsed(normalHolder());
}

TEST_P(TicketingSystemTest, HeuristicDoesNotDeprioritizeShortAdmissions) {
    enableDeprioritization(/*gate=*/true, /*heuristic=*/true, /*backgroundTasks=*/false);
    auto [client, opCtx] = makeClientAndOpCtx();

    // Admissions that held a ticket for less than the yield period (e.g. many short global lock
    // acquisitions) must not count towards the deprioritization heuristic.
    const auto threshold = gHeuristicNumAdmissionsDeprioritizeThreshold.load();
    ExecutionAdmissionContext::get(opCtx.get()).setAdmission_forTest(threshold * 10);

    auto ticket = ticketingSystem()->waitForTicketUntil(opCtx.get(), opType(), Date_t::max());
    ASSERT(ticket.has_value());

    assertOnlyHolderUsed(normalHolder());
}

TEST_P(TicketingSystemTest, BackgroundTaskDeprioritizedToLowPool) {
    enableDeprioritization(/*gate=*/true, /*heuristic=*/false, /*backgroundTasks=*/true);
    auto [client, opCtx] = makeClientAndOpCtx();

    ScopedTaskTypeBackground backgroundTask(opCtx.get());

    auto ticket = ticketingSystem()->waitForTicketUntil(opCtx.get(), opType(), Date_t::max());
    ASSERT(ticket.has_value());

    assertOnlyHolderUsed(lowHolder());
}

TEST_P(TicketingSystemTest, BackgroundTaskNotDeprioritizedWhenFlagDisabled) {
    // heuristic on so usesPrioritization() = true, but backgroundTasks off.
    enableDeprioritization(/*gate=*/true, /*heuristic=*/true, /*backgroundTasks=*/false);
    auto [client, opCtx] = makeClientAndOpCtx();

    ScopedTaskTypeBackground backgroundTask(opCtx.get());
    ExecutionAdmissionContext::get(opCtx.get()).setAdmissionsExceedingYieldPeriod_forTest(100);

    auto ticket = ticketingSystem()->waitForTicketUntil(opCtx.get(), opType(), Date_t::max());
    ASSERT(ticket.has_value());

    assertOnlyHolderUsed(normalHolder());
}

TEST_P(TicketingSystemTest, NonDeprioritizableTaskUsesNormalPool) {
    enableDeprioritization(/*gate=*/true, /*heuristic=*/true, /*backgroundTasks=*/false);
    auto [client, opCtx] = makeClientAndOpCtx();

    ScopedTaskTypeNonDeprioritizable nonDeprioritizable(opCtx.get());
    ExecutionAdmissionContext::get(opCtx.get()).setAdmissionsExceedingYieldPeriod_forTest(100);

    auto ticket = ticketingSystem()->waitForTicketUntil(opCtx.get(), opType(), Date_t::max());
    ASSERT(ticket.has_value());

    assertOnlyHolderUsed(normalHolder());
}

TEST_P(TicketingSystemTest, MultiDocTransactionNotDeprioritized) {
    enableDeprioritization(/*gate=*/true, /*heuristic=*/true, /*backgroundTasks=*/false);
    auto [client, opCtx] = makeClientAndOpCtx();

    opCtx->setInMultiDocumentTransaction();
    ExecutionAdmissionContext::get(opCtx.get()).setAdmissionsExceedingYieldPeriod_forTest(100);

    auto ticket = ticketingSystem()->waitForTicketUntil(opCtx.get(), opType(), Date_t::max());
    ASSERT(ticket.has_value());

    assertOnlyHolderUsed(normalHolder());
}

TEST_P(TicketingSystemTest, GateClosedDisablesAllDeprioritization) {
    // Gate off means usesPrioritization() = false regardless of heuristic/backgroundTasks.
    enableDeprioritization(/*gate=*/false, /*heuristic=*/true, /*backgroundTasks=*/true);
    auto [client, opCtx] = makeClientAndOpCtx();

    ExecutionAdmissionContext::get(opCtx.get()).setAdmissionsExceedingYieldPeriod_forTest(100);

    auto ticket = ticketingSystem()->waitForTicketUntil(opCtx.get(), opType(), Date_t::max());
    ASSERT(ticket.has_value());

    assertOnlyHolderUsed(normalHolder());
}

TEST_P(TicketingSystemTest, GateClosedFallsBackLowToNormal) {
    auto [client, opCtx] = makeClientAndOpCtx();

    ScopedAdmissionPriority<ExecutionAdmissionContext> lowPriority(
        opCtx.get(), AdmissionContext::Priority::kLow);

    auto ticket = ticketingSystem()->waitForTicketUntil(opCtx.get(), opType(), Date_t::max());
    ASSERT(ticket.has_value());

    assertOnlyHolderUsed(normalHolder());
}

TEST_P(TicketingSystemTest, QueueWaitTimeHistogramSeparatesQueuesAndAccumulatesPerOp) {
    using Priority = AdmissionContext::Priority;
    using QueueType = ExecutionAdmissionContext::QueueType;
    auto [client, opCtx] = makeClientAndOpCtx();
    auto& admCtx = ExecutionAdmissionContext::get(opCtx.get());
    admCtx.setOperationType(opType());

    admCtx.recordExecutionWaitedAcquisition(Milliseconds{500}, QueueType::kNormal);
    admCtx.recordExecutionWaitedAcquisition(Milliseconds{300}, QueueType::kNormal);
    admCtx.recordExecutionAcquisition(Priority::kNormal, QueueType::kNormal);
    admCtx.recordExecutionWaitedAcquisition(Milliseconds{200}, QueueType::kLow);
    admCtx.recordExecutionAcquisition(Priority::kLow, QueueType::kLow);

    ticketingSystem()->finalizeOperationStats(
        opCtx.get(), /*elapsedMicros=*/0, /*cpuUsageMicros=*/0);

    BSONObjBuilder b;
    ticketingSystem()->appendStats(b);
    auto stats = b.obj();

    // Returns the count for the bucket whose lower bound matches, or -1 if no such bucket exists.
    auto bucketCount = [](BSONElement histElem, int64_t lowerBound) -> int64_t {
        for (auto&& el : histElem.Array()) {
            BSONObj bucket = el.Obj();
            if (bucket["lowerBound"].Long() == lowerBound) {
                return bucket["count"].Long();
            }
        }
        return -1;
    };

    const std::string opName = opType() == OperationType::kRead ? "read" : "write";
    auto normalHist = stats[opName].Obj()["normalPriority"].Obj()["queueWaitTimeMicros"];
    auto lowHist = stats[opName].Obj()["lowPriority"].Obj()["queueWaitTimeMicros"];

    // Normal queue: total wait 800ms falls in the [500000us, 1000000us) bucket.
    ASSERT_EQ(bucketCount(normalHist, 500'000), 1);
    ASSERT_EQ(bucketCount(normalHist, 100'000), 0);
    // Low queue: total wait 200ms falls in the [100000us, 250000us) bucket.
    ASSERT_EQ(bucketCount(lowHist, 100'000), 1);
    ASSERT_EQ(bucketCount(lowHist, 500'000), 0);
}

TEST_P(TicketingSystemTest, QueueWaitTimeHistogramRecordsNonWaitingOpsInZeroBucket) {
    using Priority = AdmissionContext::Priority;
    using QueueType = ExecutionAdmissionContext::QueueType;
    auto [client, opCtx] = makeClientAndOpCtx();
    auto& admCtx = ExecutionAdmissionContext::get(opCtx.get());
    admCtx.setOperationType(opType());

    admCtx.recordExecutionAcquisition(Priority::kNormal, QueueType::kNormal);

    ticketingSystem()->finalizeOperationStats(
        opCtx.get(), /*elapsedMicros=*/0, /*cpuUsageMicros=*/0);

    BSONObjBuilder b;
    ticketingSystem()->appendStats(b);
    auto stats = b.obj();

    const std::string opName = opType() == OperationType::kRead ? "read" : "write";
    auto normalHist = stats[opName].Obj()["normalPriority"].Obj()["queueWaitTimeMicros"];

    // The single non-waiting acquisition lands in the [0us, 1us) "did not wait" bucket.
    for (auto&& el : normalHist.Array()) {
        BSONObj bucket = el.Obj();
        const int64_t expected = bucket["lowerBound"].Long() == 0 ? 1 : 0;
        ASSERT_EQ(bucket["count"].Long(), expected)
            << "unexpected count in bucket " << bucket["lowerBound"].Long();
    }

    auto lowHist = stats[opName].Obj()["lowPriority"].Obj()["queueWaitTimeMicros"];
    for (auto&& el : lowHist.Array()) {
        ASSERT_EQ(el.Obj()["count"].Long(), 0);
    }
}

// Op had non-exempt admissions and was load-shed. One snapshot carries both finished and shed
// counters; appendStats must merge that snapshot once.
TEST_F(TicketingSystemTestBase, LoadShedAfterAdmissionsMergesFinalizedStatsOnce) {
    auto [client, opCtx] = makeClientAndOpCtx();
    auto& admCtx = ExecutionAdmissionContext::get(opCtx.get());
    admCtx.setAdmission_forTest(3);
    admCtx.recordOperationLoadShed();

    constexpr int64_t kElapsedMicros = 1000;
    constexpr int64_t kCpuUsageMicros = 40;
    ticketingSystem()->finalizeOperationStats(opCtx.get(), kElapsedMicros, kCpuUsageMicros);

    BSONObjBuilder b;
    ticketingSystem()->appendStats(b);
    auto root = b.obj();
    auto stats = root["nonDeprioritizable"].Obj();
    ASSERT_EQ(stats["totalOpsFinished"].Long(), 1);
    ASSERT_EQ(stats["totalOpsLoadShed"].Long(), 1);
    ASSERT_EQ(stats["totalElapsedTimeMicros"].Long(), kElapsedMicros);
    ASSERT_EQ(stats["totalCPUUsageMicros"].Long(), kCpuUsageMicros);
    ASSERT_EQ(stats["totalElapsedTimeMicrosLoadShed"].Long(), kElapsedMicros);
    ASSERT_EQ(stats["totalCPUUsageLoadShed"].Long(), kCpuUsageMicros);
    ASSERT_EQ(stats["totalAdmissionsLoadShed"].Long(), 3);
    ASSERT_EQ(root["deprioritizable"].Obj()["totalOpsLoadShed"].Long(), 0);
}

// Shed before any admission: totalOpsFinished stays 0 while load-shed counters are set.
// TicketingSystem must merge on totalOpsLoadShed alone (addFinalizedIfPresent).
TEST_F(TicketingSystemTestBase, LoadShedWithoutAdmissionsRollsUpFinalizedStats) {
    auto [client, opCtx] = makeClientAndOpCtx();
    auto& admCtx = ExecutionAdmissionContext::get(opCtx.get());
    admCtx.recordOperationLoadShed();

    constexpr int64_t kElapsedMicros = 1000;
    constexpr int64_t kCpuUsageMicros = 40;
    ticketingSystem()->finalizeOperationStats(opCtx.get(), kElapsedMicros, kCpuUsageMicros);

    BSONObjBuilder b;
    ticketingSystem()->appendStats(b);
    auto root = b.obj();
    auto stats = root["nonDeprioritizable"].Obj();
    ASSERT_EQ(stats["totalOpsFinished"].Long(), 0);
    ASSERT_EQ(stats["totalOpsLoadShed"].Long(), 1);
    ASSERT_EQ(stats["totalElapsedTimeMicrosLoadShed"].Long(), kElapsedMicros);
    ASSERT_EQ(stats["totalCPUUsageLoadShed"].Long(), kCpuUsageMicros);
    ASSERT_EQ(stats["totalAdmissionsLoadShed"].Long(), 0);
    ASSERT_EQ(stats["totalCPUUsageMicros"].Long(), 0);
    ASSERT_EQ(stats["totalElapsedTimeMicros"].Long(), 0);
    ASSERT_EQ(root["deprioritizable"].Obj()["totalOpsLoadShed"].Long(), 0);
    ASSERT_EQ(root["deprioritizable"].Obj()["totalOpsFinished"].Long(), 0);
}

class TicketingSystemReleaseAccountingTest : public TicketingSystemTest {
protected:
    static constexpr Milliseconds kYieldPeriod{10};

    TicketHolder::ReleaseCallback releaseCallback() const override {
        return [](AdmissionContext* admCtx, Microseconds timeProcessed) {
            static_cast<ExecutionAdmissionContext*>(admCtx)->recordExecutionRelease(timeProcessed);
        };
    }

    void advanceTickSource(Microseconds amount) {
        static_cast<TickSourceMock<Microseconds>*>(_svcCtx->getTickSource())->advance(amount);
    }

private:
    unittest::ServerParameterGuard _yieldPeriod{"internalQueryExecYieldPeriodMS",
                                                durationCount<Milliseconds>(kYieldPeriod)};
    unittest::ServerParameterGuard _threshold{
        "executionControlHeuristicNumAdmissionsDeprioritizeThreshold", 1};
};

INSTANTIATE_TEST_SUITE_P(ReadAndWrite,
                         TicketingSystemReleaseAccountingTest,
                         testing::Values(OperationType::kRead, OperationType::kWrite));

TEST_P(TicketingSystemReleaseAccountingTest,
       AdmissionHeldForYieldPeriodDeprioritizesNextAdmission) {
    enableDeprioritization(/*gate=*/true, /*heuristic=*/true, /*backgroundTasks=*/false);
    auto [client, opCtx] = makeClientAndOpCtx();
    auto& admCtx = ExecutionAdmissionContext::get(opCtx.get());

    auto ticket = ticketingSystem()->waitForTicketUntil(opCtx.get(), opType(), Date_t::max());
    ASSERT(ticket.has_value());
    assertOnlyHolderUsed(normalHolder());

    advanceTickSource(kYieldPeriod);
    ticket.reset();
    ASSERT_EQ(admCtx.getAdmissionsExceedingYieldPeriod(), 1);

    ticket = ticketingSystem()->waitForTicketUntil(opCtx.get(), opType(), Date_t::max());
    ASSERT(ticket.has_value());
    assertOnlyHolderUsed(lowHolder());
}

TEST_P(TicketingSystemReleaseAccountingTest, ShortAdmissionsDoNotDeprioritize) {
    enableDeprioritization(/*gate=*/true, /*heuristic=*/true, /*backgroundTasks=*/false);
    auto [client, opCtx] = makeClientAndOpCtx();
    auto& admCtx = ExecutionAdmissionContext::get(opCtx.get());

    for (int i = 0; i < 5; ++i) {
        auto ticket = ticketingSystem()->waitForTicketUntil(opCtx.get(), opType(), Date_t::max());
        ASSERT(ticket.has_value());
        assertOnlyHolderUsed(normalHolder());
        advanceTickSource(kYieldPeriod - Microseconds{1});
    }
    ASSERT_EQ(admCtx.getAdmissionsExceedingYieldPeriod(), 0);
}

// The last admission's hold counts towards the threshold only after its deprioritization decision
// was made, so it must not change how the operation's finalized stats are classified.
TEST_P(TicketingSystemReleaseAccountingTest, FinalizedStatsIgnoreLastAdmissionHold) {
    enableDeprioritization(/*gate=*/true, /*heuristic=*/true, /*backgroundTasks=*/false);
    auto [client, opCtx] = makeClientAndOpCtx();

    auto ticket = ticketingSystem()->waitForTicketUntil(opCtx.get(), opType(), Date_t::max());
    ASSERT(ticket.has_value());
    assertOnlyHolderUsed(normalHolder());
    advanceTickSource(kYieldPeriod);
    ticket.reset();

    ticketingSystem()->finalizeOperationStats(
        opCtx.get(), /*elapsedMicros=*/0, /*cpuUsageMicros=*/0);

    BSONObjBuilder b;
    ticketingSystem()->appendStats(b);
    auto root = b.obj();
    // Since the operation was at no point during its actual execution deprioritizable, it should be
    // bucketed as nonDeprioritizable.
    ASSERT_EQ(root["nonDeprioritizable"].Obj()["totalOpsFinished"].Long(), 1);
    ASSERT_EQ(root["deprioritizable"].Obj()["totalOpsFinished"].Long(), 0);
}

// An exempt acquisition after the last admission isn't a deprioritization decision, so it must not
// change how the operation's finalized stats are classified.
TEST_P(TicketingSystemReleaseAccountingTest, FinalizedStatsIgnoreTrailingExemptAdmission) {
    enableDeprioritization(/*gate=*/true, /*heuristic=*/true, /*backgroundTasks=*/false);
    auto [client, opCtx] = makeClientAndOpCtx();

    auto ticket = ticketingSystem()->waitForTicketUntil(opCtx.get(), opType(), Date_t::max());
    ASSERT(ticket.has_value());
    assertOnlyHolderUsed(normalHolder());
    advanceTickSource(kYieldPeriod);
    ticket.reset();

    {
        ScopedAdmissionPriority<ExecutionAdmissionContext> exemptPriority(
            opCtx.get(), AdmissionContext::Priority::kExempt);
        ticket = ticketingSystem()->waitForTicketUntil(opCtx.get(), opType(), Date_t::max());
        ASSERT(ticket.has_value());
        ticket.reset();
    }

    ticketingSystem()->finalizeOperationStats(
        opCtx.get(), /*elapsedMicros=*/0, /*cpuUsageMicros=*/0);

    BSONObjBuilder b;
    ticketingSystem()->appendStats(b);
    auto root = b.obj();
    ASSERT_EQ(root["nonDeprioritizable"].Obj()["totalOpsFinished"].Long(), 1);
    ASSERT_EQ(root["deprioritizable"].Obj()["totalOpsFinished"].Long(), 0);
}

TEST_P(TicketingSystemReleaseAccountingTest, FinalizedStatsOfDeprioritizedOperation) {
    enableDeprioritization(/*gate=*/true, /*heuristic=*/true, /*backgroundTasks=*/false);
    auto [client, opCtx] = makeClientAndOpCtx();

    auto ticket = ticketingSystem()->waitForTicketUntil(opCtx.get(), opType(), Date_t::max());
    ASSERT(ticket.has_value());
    advanceTickSource(kYieldPeriod);
    ticket.reset();

    // The second admission is deprioritized, so the operation's finalized stats are too.
    ticket = ticketingSystem()->waitForTicketUntil(opCtx.get(), opType(), Date_t::max());
    ASSERT(ticket.has_value());
    assertOnlyHolderUsed(lowHolder());
    ticket.reset();

    ticketingSystem()->finalizeOperationStats(
        opCtx.get(), /*elapsedMicros=*/0, /*cpuUsageMicros=*/0);

    BSONObjBuilder b;
    ticketingSystem()->appendStats(b);
    auto root = b.obj();
    ASSERT_EQ(root["nonDeprioritizable"].Obj()["totalOpsFinished"].Long(), 0);
    ASSERT_EQ(root["deprioritizable"].Obj()["totalOpsFinished"].Long(), 1);
}

}  // namespace
}  // namespace mongo::admission::execution_control
