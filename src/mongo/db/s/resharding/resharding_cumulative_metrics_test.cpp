// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0


#include "mongo/db/s/resharding/resharding_cumulative_metrics.h"

#include "mongo/bson/bsonobj.h"
#include "mongo/db/s/resharding/resharding_metrics_test_fixture.h"
#include "mongo/logv2/log_attr.h"
#include "mongo/logv2/log_component.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/duration.h"
#include "mongo/util/time_support.h"

#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

#include <boost/move/utility_core.hpp>
#include <boost/none.hpp>
#include <boost/optional.hpp>
#include <boost/optional/optional.hpp>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kTest

namespace mongo {
namespace {

constexpr auto kResharding = "resharding";

class ReshardingCumulativeMetricsTest : public ReshardingMetricsTestFixture {
protected:
    void setUp() override {
        ReshardingMetricsTestFixture::setUp();
        _reshardingCumulativeMetrics =
            static_cast<ReshardingCumulativeMetrics*>(_cumulativeMetrics.get());
    }

    std::string_view getRootSectionName() override {
        return kResharding;
    }

    template <typename T>
    std::string_view fieldNameFor(T state) {
        auto maybeFieldName = ReshardingCumulativeMetrics::fieldNameFor(state);
        invariant(maybeFieldName.has_value());
        return *maybeFieldName;
    }

    BSONObj getStateSubObj(const ReshardingCumulativeMetrics* metrics) {
        BSONObjBuilder bob;
        metrics->reportForServerStatus(&bob);
        auto report = bob.done();
        return report.getObjectField(kResharding).getObjectField("currentInSteps").getOwned();
    }

    bool checkCoordinateStateField(const ReshardingCumulativeMetrics* metrics,
                                   boost::optional<CoordinatorStateEnum> expectedState) {
        auto serverStatusSubObj = getStateSubObj(metrics);
        std::map<std::string, int> expectedStateFieldCount;

        auto addExpectedField = [&](CoordinatorStateEnum stateToPopulate) {
            expectedStateFieldCount.emplace(
                fieldNameFor(stateToPopulate),
                ((expectedState && (stateToPopulate == expectedState)) ? 1 : 0));
        };

        addExpectedField(CoordinatorStateEnum::kInitializing);
        addExpectedField(CoordinatorStateEnum::kPreparingToDonate);
        addExpectedField(CoordinatorStateEnum::kCloning);
        addExpectedField(CoordinatorStateEnum::kApplying);
        addExpectedField(CoordinatorStateEnum::kBlockingWrites);
        addExpectedField(CoordinatorStateEnum::kAborting);
        addExpectedField(CoordinatorStateEnum::kCommitting);

        for (const auto& fieldNameAndState : expectedStateFieldCount) {
            const auto actualValue = serverStatusSubObj.getIntField(fieldNameAndState.first);
            if (actualValue != fieldNameAndState.second) {
                LOGV2_DEBUG(6438600,
                            0,
                            "coordinator state field value does not match expected value",
                            "field"_attr = fieldNameAndState.first,
                            "serverStatus"_attr = serverStatusSubObj);
                return false;
            }
        }

        return true;
    }

    bool checkDonorStateField(const ReshardingCumulativeMetrics* metrics,
                              boost::optional<DonorStateEnum> expectedState) {
        auto serverStatusSubObj = getStateSubObj(metrics);
        std::map<std::string, int> expectedStateFieldCount;

        auto addExpectedField = [&](DonorStateEnum stateToPopulate) {
            expectedStateFieldCount.emplace(
                fieldNameFor(stateToPopulate),
                ((expectedState && (stateToPopulate == expectedState)) ? 1 : 0));
        };

        addExpectedField(DonorStateEnum::kPreparingToDonate);
        addExpectedField(DonorStateEnum::kDonatingInitialData);
        addExpectedField(DonorStateEnum::kDonatingOplogEntries);
        addExpectedField(DonorStateEnum::kPreparingToBlockWrites);
        addExpectedField(DonorStateEnum::kError);
        addExpectedField(DonorStateEnum::kBlockingWrites);
        addExpectedField(DonorStateEnum::kDone);

        for (const auto& fieldNameAndState : expectedStateFieldCount) {
            const auto actualValue = serverStatusSubObj.getIntField(fieldNameAndState.first);
            if (actualValue != fieldNameAndState.second) {
                LOGV2_DEBUG(6438701,
                            0,
                            "Donor state field value does not match expected value",
                            "field"_attr = fieldNameAndState.first,
                            "serverStatus"_attr = serverStatusSubObj);
                return false;
            }
        }

        return true;
    }

    bool checkRecipientStateField(const ReshardingCumulativeMetrics* metrics,
                                  boost::optional<RecipientStateEnum> expectedState) {
        auto serverStatusSubObj = getStateSubObj(metrics);
        std::map<std::string, int> expectedStateFieldCount;

        auto addExpectedField = [&](RecipientStateEnum stateToPopulate) {
            expectedStateFieldCount.emplace(
                fieldNameFor(stateToPopulate),
                ((expectedState && (stateToPopulate == expectedState)) ? 1 : 0));
        };

        addExpectedField(RecipientStateEnum::kAwaitingFetchTimestamp);
        addExpectedField(RecipientStateEnum::kCreatingCollection);
        addExpectedField(RecipientStateEnum::kCloning);
        addExpectedField(RecipientStateEnum::kBuildingIndex);
        addExpectedField(RecipientStateEnum::kApplying);
        addExpectedField(RecipientStateEnum::kError);
        addExpectedField(RecipientStateEnum::kStrictConsistency);
        addExpectedField(RecipientStateEnum::kDone);

        for (const auto& fieldNameAndState : expectedStateFieldCount) {
            const auto actualValue = serverStatusSubObj.getIntField(fieldNameAndState.first);
            if (actualValue != fieldNameAndState.second) {
                LOGV2_DEBUG(6438901,
                            0,
                            "Recipient state field value does not match expected value",
                            "field"_attr = fieldNameAndState.first,
                            "serverStatus"_attr = serverStatusSubObj);
                return false;
            }
        }

        return true;
    }

    ReshardingCumulativeMetrics* _reshardingCumulativeMetrics;
};

class ScopedObserverMock {
public:
    using Ptr = std::unique_ptr<ScopedObserverMock>;

    ScopedObserverMock(Date_t startTime,
                       int64_t timeRemaining,
                       ClockSource* clockSource,
                       ReshardingCumulativeMetrics* parent)
        : _mock{startTime, timeRemaining},
          _scopedOpObserver{parent->registerInstanceMetrics(&_mock)} {}

private:
    ObserverMock _mock;
    ReshardingCumulativeMetrics::UniqueScopedObserver _scopedOpObserver;
};

TEST_F(ReshardingCumulativeMetricsTest, ReportContainsInsertsDuringFetching) {
    ObserverMock recipient{Date_t::fromMillisSinceEpoch(100), 100, 100, Role::kRecipient};
    auto ignore = _reshardingCumulativeMetrics->registerInstanceMetrics(&recipient);

    auto latencies = getCumulativeMetricsReportForSection(kLatencies);
    ASSERT_EQ(latencies.getIntField("oplogFetchingTotalLocalInserts"), 0);
    ASSERT_EQ(latencies.getIntField("oplogFetchingTotalLocalInsertTimeMillis"), 0);

    _reshardingCumulativeMetrics->onLocalInsertDuringOplogFetching(Milliseconds(17));

    latencies = getCumulativeMetricsReportForSection(kLatencies);
    ASSERT_EQ(latencies.getIntField("oplogFetchingTotalLocalInserts"), 1);
    ASSERT_EQ(latencies.getIntField("oplogFetchingTotalLocalInsertTimeMillis"), 17);
}

TEST_F(ReshardingCumulativeMetricsTest, ReportContainsCoordinatorRetriesByLabel) {
    ObserverMock coordinator{Date_t::fromMillisSinceEpoch(100), 100, 100, Role::kCoordinator};
    auto ignore = _reshardingCumulativeMetrics->registerInstanceMetrics(&coordinator);

    BSONObjBuilder bob;
    _reshardingCumulativeMetrics->reportForServerStatus(&bob);
    auto report = bob.done();
    ASSERT_FALSE(report.getObjectField(kResharding).hasField("coordinatorRetries"));

    _reshardingCumulativeMetrics->onCoordinatorRetry("_initializeCoordinator");
    _reshardingCumulativeMetrics->onCoordinatorRetry("_initializeCoordinator");
    _reshardingCumulativeMetrics->onCoordinatorRetry("_runUntilReadyToCommit");

    BSONObjBuilder bob2;
    _reshardingCumulativeMetrics->reportForServerStatus(&bob2);
    auto retries =
        bob2.done().getObjectField(kResharding).getObjectField("coordinatorRetries").getOwned();
    ASSERT_EQ(retries.getIntField("_initializeCoordinator"), 2);
    ASSERT_EQ(retries.getIntField("_runUntilReadyToCommit"), 1);
}

TEST_F(ReshardingCumulativeMetricsTest, ReportContainsBatchRetrievedDuringApplying) {
    ObserverMock recipient{Date_t::fromMillisSinceEpoch(100), 100, 100, Role::kRecipient};
    auto ignore = _reshardingCumulativeMetrics->registerInstanceMetrics(&recipient);

    auto latencies = getCumulativeMetricsReportForSection(kLatencies);
    ASSERT_EQ(latencies.getIntField("oplogApplyingTotalLocalBatchesRetrieved"), 0);
    ASSERT_EQ(latencies.getIntField("oplogApplyingTotalLocalBatchRetrievalTimeMillis"), 0);

    _reshardingCumulativeMetrics->onBatchRetrievedDuringOplogApplying(Milliseconds(39));

    latencies = getCumulativeMetricsReportForSection(kLatencies);
    ASSERT_EQ(latencies.getIntField("oplogApplyingTotalLocalBatchesRetrieved"), 1);
    ASSERT_EQ(latencies.getIntField("oplogApplyingTotalLocalBatchRetrievalTimeMillis"), 39);
}

TEST_F(ReshardingCumulativeMetricsTest, ReportContainsBatchApplied) {
    ObserverMock recipient{Date_t::fromMillisSinceEpoch(100), 100, 100, Role::kRecipient};
    auto ignore = _reshardingCumulativeMetrics->registerInstanceMetrics(&recipient);

    auto latencies = getCumulativeMetricsReportForSection(kLatencies);
    ASSERT_EQ(latencies.getIntField("oplogApplyingTotalLocalBatchesApplied"), 0);
    ASSERT_EQ(latencies.getIntField("oplogApplyingTotalLocalBatchApplyTimeMillis"), 0);

    _reshardingCumulativeMetrics->onOplogLocalBatchApplied(Milliseconds(333));

    latencies = getCumulativeMetricsReportForSection(kLatencies);
    ASSERT_EQ(latencies.getIntField("oplogApplyingTotalLocalBatchesApplied"), 1);
    ASSERT_EQ(latencies.getIntField("oplogApplyingTotalLocalBatchApplyTimeMillis"), 333);
}

TEST_F(ReshardingCumulativeMetricsTest, ReportContainsInsertsApplied) {
    ObserverMock recipient{Date_t::fromMillisSinceEpoch(100), 100, 100, Role::kRecipient};
    auto ignore = _reshardingCumulativeMetrics->registerInstanceMetrics(&recipient);

    auto active = getCumulativeMetricsReportForSection(kActive);
    ASSERT_EQ(active.getIntField("insertsApplied"), 0);

    _reshardingCumulativeMetrics->onInsertApplied();

    active = getCumulativeMetricsReportForSection(kActive);
    ASSERT_EQ(active.getIntField("insertsApplied"), 1);
}

TEST_F(ReshardingCumulativeMetricsTest, ReportContainsUpdatesApplied) {
    ObserverMock recipient{Date_t::fromMillisSinceEpoch(100), 100, 100, Role::kRecipient};
    auto ignore = _reshardingCumulativeMetrics->registerInstanceMetrics(&recipient);

    auto active = getCumulativeMetricsReportForSection(kActive);
    ASSERT_EQ(active.getIntField("updatesApplied"), 0);

    _reshardingCumulativeMetrics->onUpdateApplied();

    active = getCumulativeMetricsReportForSection(kActive);
    ASSERT_EQ(active.getIntField("updatesApplied"), 1);
}

TEST_F(ReshardingCumulativeMetricsTest, ReportContainsDeletesApplied) {
    ObserverMock recipient{Date_t::fromMillisSinceEpoch(100), 100, 100, Role::kRecipient};
    auto ignore = _reshardingCumulativeMetrics->registerInstanceMetrics(&recipient);

    auto active = getCumulativeMetricsReportForSection(kActive);
    ASSERT_EQ(active.getIntField("deletesApplied"), 0);

    _reshardingCumulativeMetrics->onDeleteApplied();

    active = getCumulativeMetricsReportForSection(kActive);
    ASSERT_EQ(active.getIntField("deletesApplied"), 1);
}

TEST_F(ReshardingCumulativeMetricsTest, ReportContainsOplogEntriesFetched) {
    ObserverMock recipient{Date_t::fromMillisSinceEpoch(100), 100, 100, Role::kRecipient};
    auto ignore = _reshardingCumulativeMetrics->registerInstanceMetrics(&recipient);

    auto active = getCumulativeMetricsReportForSection(kActive);
    ASSERT_EQ(active.getIntField("oplogEntriesFetched"), 0);

    auto latencies = getCumulativeMetricsReportForSection(kLatencies);
    ASSERT_EQ(latencies.getIntField("oplogFetchingTotalRemoteBatchesRetrieved"), 0);
    ASSERT_EQ(latencies.getIntField("oplogFetchingTotalRemoteBatchRetrievalTimeMillis"), 0);

    _reshardingCumulativeMetrics->onOplogEntriesFetched(123);
    _reshardingCumulativeMetrics->onBatchRetrievedDuringOplogFetching(Milliseconds(43));

    active = getCumulativeMetricsReportForSection(kActive);
    ASSERT_EQ(active.getIntField("oplogEntriesFetched"), 123);

    latencies = getCumulativeMetricsReportForSection(kLatencies);
    ASSERT_EQ(latencies.getIntField("oplogFetchingTotalRemoteBatchesRetrieved"), 1);
    ASSERT_EQ(latencies.getIntField("oplogFetchingTotalRemoteBatchRetrievalTimeMillis"), 43);
}

TEST_F(ReshardingCumulativeMetricsTest, ReportContainsOplogEntriesApplied) {
    ObserverMock recipient{Date_t::fromMillisSinceEpoch(100), 100, 100, Role::kRecipient};
    auto ignore = _reshardingCumulativeMetrics->registerInstanceMetrics(&recipient);

    auto active = getCumulativeMetricsReportForSection(kActive);
    ASSERT_EQ(active.getIntField("oplogEntriesApplied"), 0);

    _reshardingCumulativeMetrics->onOplogEntriesApplied(99);

    active = getCumulativeMetricsReportForSection(kActive);
    ASSERT_EQ(active.getIntField("oplogEntriesApplied"), 99);
}

TEST_F(ReshardingCumulativeMetricsTest,
       SimulatedNormalCoordinatorStateTransitionReportsStateCorrectly) {
    ObserverMock coordinator{Date_t::fromMillisSinceEpoch(200), 400, 300, Role::kCoordinator};
    auto ignore = _reshardingCumulativeMetrics->registerInstanceMetrics(&coordinator);

    ASSERT(checkCoordinateStateField(_reshardingCumulativeMetrics, CoordinatorStateEnum::kUnused));

    boost::optional<CoordinatorStateEnum> prevState;
    boost::optional<CoordinatorStateEnum> nextState;

    auto simulateTransitionTo = [&](boost::optional<CoordinatorStateEnum> newState) {
        prevState = nextState;
        nextState = newState;
        _reshardingCumulativeMetrics->onStateTransition(prevState, nextState);
        return checkCoordinateStateField(_reshardingCumulativeMetrics, nextState);
    };

    ASSERT(simulateTransitionTo(CoordinatorStateEnum::kUnused));
    ASSERT(simulateTransitionTo(CoordinatorStateEnum::kInitializing));
    ASSERT(simulateTransitionTo(CoordinatorStateEnum::kPreparingToDonate));
    ASSERT(simulateTransitionTo(CoordinatorStateEnum::kCloning));
    ASSERT(simulateTransitionTo(CoordinatorStateEnum::kBlockingWrites));
    ASSERT(simulateTransitionTo(CoordinatorStateEnum::kCommitting));
    ASSERT(simulateTransitionTo(CoordinatorStateEnum::kDone));
    ASSERT(simulateTransitionTo(boost::none));
}

TEST_F(ReshardingCumulativeMetricsTest,
       SimulatedAbortedCoordinatorStateTransitionReportsStateCorrectly) {
    ObserverMock coordinator{Date_t::fromMillisSinceEpoch(200), 400, 300, Role::kCoordinator};
    auto ignore = _reshardingCumulativeMetrics->registerInstanceMetrics(&coordinator);

    ASSERT(checkCoordinateStateField(_reshardingCumulativeMetrics, CoordinatorStateEnum::kUnused));

    boost::optional<CoordinatorStateEnum> prevState;
    boost::optional<CoordinatorStateEnum> nextState;

    auto simulateTransitionTo = [&](boost::optional<CoordinatorStateEnum> newState) {
        prevState = nextState;
        nextState = newState;
        _reshardingCumulativeMetrics->onStateTransition(prevState, nextState);
        return checkCoordinateStateField(_reshardingCumulativeMetrics, nextState);
    };

    ASSERT(simulateTransitionTo(CoordinatorStateEnum::kUnused));
    ASSERT(simulateTransitionTo(CoordinatorStateEnum::kInitializing));
    ASSERT(simulateTransitionTo(CoordinatorStateEnum::kPreparingToDonate));
    ASSERT(simulateTransitionTo(CoordinatorStateEnum::kAborting));
    ASSERT(simulateTransitionTo(boost::none));
}

TEST_F(ReshardingCumulativeMetricsTest,
       SimulatedSteppedDownCoordinatorStateFromUnusedReportsStateCorrectly) {
    ObserverMock coordinator{Date_t::fromMillisSinceEpoch(200), 400, 300, Role::kCoordinator};
    auto ignore = _reshardingCumulativeMetrics->registerInstanceMetrics(&coordinator);

    boost::optional<CoordinatorStateEnum> initState = CoordinatorStateEnum::kUnused;
    ASSERT(checkCoordinateStateField(_reshardingCumulativeMetrics, initState));

    _reshardingCumulativeMetrics->onStateTransition(initState, {boost::none});
    ASSERT(checkCoordinateStateField(_reshardingCumulativeMetrics, initState));
}

TEST_F(ReshardingCumulativeMetricsTest,
       SimulatedSteppedDownCoordinatorStateTransitionReportsStateCorrectly) {
    ObserverMock coordinator{Date_t::fromMillisSinceEpoch(200), 400, 300, Role::kCoordinator};
    auto ignore = _reshardingCumulativeMetrics->registerInstanceMetrics(&coordinator);

    ASSERT(checkCoordinateStateField(_reshardingCumulativeMetrics, CoordinatorStateEnum::kUnused));

    boost::optional<CoordinatorStateEnum> prevState;
    boost::optional<CoordinatorStateEnum> nextState;

    auto simulateTransitionTo = [&](boost::optional<CoordinatorStateEnum> newState) {
        prevState = nextState;
        nextState = newState;
        _reshardingCumulativeMetrics->onStateTransition(prevState, nextState);
        return checkCoordinateStateField(_reshardingCumulativeMetrics, nextState);
    };

    ASSERT(simulateTransitionTo(CoordinatorStateEnum::kUnused));
    ASSERT(simulateTransitionTo(CoordinatorStateEnum::kInitializing));
    ASSERT(simulateTransitionTo(CoordinatorStateEnum::kPreparingToDonate));
    ASSERT(simulateTransitionTo(boost::none));
}

TEST_F(ReshardingCumulativeMetricsTest, SimulatedNormalDonorStateTransitionReportsStateCorrectly) {
    ObserverMock donor{Date_t::fromMillisSinceEpoch(200), 400, 300, Role::kDonor};
    auto ignore = _reshardingCumulativeMetrics->registerInstanceMetrics(&donor);

    ASSERT(checkDonorStateField(_reshardingCumulativeMetrics, DonorStateEnum::kUnused));

    boost::optional<DonorStateEnum> prevState;
    boost::optional<DonorStateEnum> nextState;

    auto simulateTransitionTo = [&](boost::optional<DonorStateEnum> newState) {
        prevState = nextState;
        nextState = newState;
        _reshardingCumulativeMetrics->onStateTransition(prevState, nextState);
        return checkDonorStateField(_reshardingCumulativeMetrics, nextState);
    };

    ASSERT(simulateTransitionTo(DonorStateEnum::kUnused));
    ASSERT(simulateTransitionTo(DonorStateEnum::kPreparingToDonate));
    ASSERT(simulateTransitionTo(DonorStateEnum::kDonatingInitialData));
    ASSERT(simulateTransitionTo(DonorStateEnum::kDonatingOplogEntries));
    ASSERT(simulateTransitionTo(DonorStateEnum::kPreparingToBlockWrites));
    ASSERT(simulateTransitionTo(DonorStateEnum::kBlockingWrites));
    ASSERT(simulateTransitionTo(DonorStateEnum::kDone));
    ASSERT(simulateTransitionTo(boost::none));
}

TEST_F(ReshardingCumulativeMetricsTest, SimulatedAbortedDonorStateTransitionReportsStateCorrectly) {
    ObserverMock donor{Date_t::fromMillisSinceEpoch(200), 400, 300, Role::kDonor};
    auto ignore = _reshardingCumulativeMetrics->registerInstanceMetrics(&donor);

    ASSERT(checkDonorStateField(_reshardingCumulativeMetrics, DonorStateEnum::kUnused));

    boost::optional<DonorStateEnum> prevState;
    boost::optional<DonorStateEnum> nextState;

    auto simulateTransitionTo = [&](boost::optional<DonorStateEnum> newState) {
        prevState = nextState;
        nextState = newState;
        _reshardingCumulativeMetrics->onStateTransition(prevState, nextState);
        return checkDonorStateField(_reshardingCumulativeMetrics, nextState);
    };

    ASSERT(simulateTransitionTo(DonorStateEnum::kUnused));
    ASSERT(simulateTransitionTo(DonorStateEnum::kPreparingToDonate));
    ASSERT(simulateTransitionTo(DonorStateEnum::kError));
    ASSERT(simulateTransitionTo(DonorStateEnum::kDone));
    ASSERT(simulateTransitionTo(boost::none));
}

TEST_F(ReshardingCumulativeMetricsTest,
       SimulatedSteppedDownDonorStateFromUnusedReportsStateCorrectly) {
    ObserverMock donor{Date_t::fromMillisSinceEpoch(200), 400, 300, Role::kDonor};
    auto ignore = _reshardingCumulativeMetrics->registerInstanceMetrics(&donor);

    boost::optional<DonorStateEnum> initState = DonorStateEnum::kUnused;
    ASSERT(checkDonorStateField(_reshardingCumulativeMetrics, initState));

    _reshardingCumulativeMetrics->onStateTransition(initState, {boost::none});
    ASSERT(checkDonorStateField(_reshardingCumulativeMetrics, initState));
}

TEST_F(ReshardingCumulativeMetricsTest,
       SimulatedSteppedDownDonorStateTransitionReportsStateCorrectly) {
    ObserverMock donor{Date_t::fromMillisSinceEpoch(200), 400, 300, Role::kDonor};
    auto ignore = _reshardingCumulativeMetrics->registerInstanceMetrics(&donor);

    ASSERT(checkDonorStateField(_reshardingCumulativeMetrics, DonorStateEnum::kUnused));

    boost::optional<DonorStateEnum> prevState;
    boost::optional<DonorStateEnum> nextState;

    auto simulateTransitionTo = [&](boost::optional<DonorStateEnum> newState) {
        prevState = nextState;
        nextState = newState;
        _reshardingCumulativeMetrics->onStateTransition(prevState, nextState);
        return checkDonorStateField(_reshardingCumulativeMetrics, nextState);
    };

    ASSERT(simulateTransitionTo(DonorStateEnum::kUnused));
    ASSERT(simulateTransitionTo(DonorStateEnum::kPreparingToDonate));
    ASSERT(simulateTransitionTo(DonorStateEnum::kDonatingInitialData));
    ASSERT(simulateTransitionTo(boost::none));
}

TEST_F(ReshardingCumulativeMetricsTest,
       SimulatedNormalRecipientStateTransitionReportsStateCorrectly) {
    ObserverMock recipient{Date_t::fromMillisSinceEpoch(200), 400, 300, Role::kRecipient};
    auto ignore = _reshardingCumulativeMetrics->registerInstanceMetrics(&recipient);

    ASSERT(checkRecipientStateField(_reshardingCumulativeMetrics, RecipientStateEnum::kUnused));

    boost::optional<RecipientStateEnum> prevState;
    boost::optional<RecipientStateEnum> nextState;

    auto simulateTransitionTo = [&](boost::optional<RecipientStateEnum> newState) {
        prevState = nextState;
        nextState = newState;
        _reshardingCumulativeMetrics->onStateTransition(prevState, nextState);
        return checkRecipientStateField(_reshardingCumulativeMetrics, nextState);
    };

    ASSERT(simulateTransitionTo(RecipientStateEnum::kUnused));
    ASSERT(simulateTransitionTo(RecipientStateEnum::kAwaitingFetchTimestamp));
    ASSERT(simulateTransitionTo(RecipientStateEnum::kCreatingCollection));
    ASSERT(simulateTransitionTo(RecipientStateEnum::kCloning));
    ASSERT(simulateTransitionTo(RecipientStateEnum::kApplying));
    ASSERT(simulateTransitionTo(RecipientStateEnum::kStrictConsistency));
    ASSERT(simulateTransitionTo(RecipientStateEnum::kDone));
    ASSERT(simulateTransitionTo(boost::none));
}

TEST_F(ReshardingCumulativeMetricsTest,
       SimulatedAbortedRecipientStateTransitionReportsStateCorrectly) {
    ObserverMock recipient{Date_t::fromMillisSinceEpoch(200), 400, 300, Role::kRecipient};
    auto ignore = _reshardingCumulativeMetrics->registerInstanceMetrics(&recipient);

    ASSERT(checkRecipientStateField(_reshardingCumulativeMetrics, RecipientStateEnum::kUnused));

    boost::optional<RecipientStateEnum> prevState;
    boost::optional<RecipientStateEnum> nextState;

    auto simulateTransitionTo = [&](boost::optional<RecipientStateEnum> newState) {
        prevState = nextState;
        nextState = newState;
        _reshardingCumulativeMetrics->onStateTransition(prevState, nextState);
        return checkRecipientStateField(_reshardingCumulativeMetrics, nextState);
    };

    ASSERT(simulateTransitionTo(RecipientStateEnum::kUnused));
    ASSERT(simulateTransitionTo(RecipientStateEnum::kAwaitingFetchTimestamp));
    ASSERT(simulateTransitionTo(RecipientStateEnum::kError));
    ASSERT(simulateTransitionTo(boost::none));
}

TEST_F(ReshardingCumulativeMetricsTest,
       SimulatedSteppedDownRecipientStateFromUnusedReportsStateCorrectly) {
    ObserverMock recipient{Date_t::fromMillisSinceEpoch(200), 400, 300, Role::kRecipient};
    auto ignore = _reshardingCumulativeMetrics->registerInstanceMetrics(&recipient);

    boost::optional<RecipientStateEnum> initState = RecipientStateEnum::kUnused;
    ASSERT(checkRecipientStateField(_reshardingCumulativeMetrics, initState));

    _reshardingCumulativeMetrics->onStateTransition(initState, {boost::none});
    ASSERT(checkRecipientStateField(_reshardingCumulativeMetrics, initState));
}

TEST_F(ReshardingCumulativeMetricsTest,
       SimulatedSteppedDownRecipientStateTransitionReportsStateCorrectly) {
    ObserverMock recipient{Date_t::fromMillisSinceEpoch(200), 400, 300, Role::kRecipient};
    auto ignore = _reshardingCumulativeMetrics->registerInstanceMetrics(&recipient);

    ASSERT(checkRecipientStateField(_reshardingCumulativeMetrics, RecipientStateEnum::kUnused));

    boost::optional<RecipientStateEnum> prevState;
    boost::optional<RecipientStateEnum> nextState;

    auto simulateTransitionTo = [&](boost::optional<RecipientStateEnum> newState) {
        prevState = nextState;
        nextState = newState;
        _reshardingCumulativeMetrics->onStateTransition(prevState, nextState);
        return checkRecipientStateField(_reshardingCumulativeMetrics, nextState);
    };

    ASSERT(simulateTransitionTo(RecipientStateEnum::kUnused));
    ASSERT(simulateTransitionTo(RecipientStateEnum::kAwaitingFetchTimestamp));
    ASSERT(simulateTransitionTo(RecipientStateEnum::kCreatingCollection));
    ASSERT(simulateTransitionTo(boost::none));
}

TEST_F(ReshardingCumulativeMetricsTest, ReportContainsRunCount) {
    ObserverMock coordinator{Date_t::fromMillisSinceEpoch(200), 400, 300, Role::kCoordinator};
    auto ignore = _reshardingCumulativeMetrics->registerInstanceMetrics(&coordinator);

    {
        BSONObjBuilder bob;
        _reshardingCumulativeMetrics->reportForServerStatus(&bob);
        auto report = bob.done();
        ASSERT_EQ(report.getObjectField(kResharding).getIntField("countStarted"), 0);
        ASSERT_EQ(report.getObjectField(kResharding).getIntField("countSameKeyStarted"), 0);
    }

    auto uuidOne = UUID::gen();
    auto uuidTwo = UUID::gen();

    _reshardingCumulativeMetrics->onStarted({.reshardingUUID = uuidOne});
    _reshardingCumulativeMetrics->onStarted(
        {.reshardingUUID = uuidTwo, .isSameKeyResharding = true});

    {
        BSONObjBuilder bob;
        _reshardingCumulativeMetrics->reportForServerStatus(&bob);
        auto report = bob.done();
        ASSERT_EQ(report.getObjectField(kResharding).getIntField("countStarted"), 2);
        ASSERT_EQ(report.getObjectField(kResharding).getIntField("countSameKeyStarted"), 1);
    }
}

TEST_F(ReshardingCumulativeMetricsTest, ReportContainsSucceededCount) {
    ObserverMock coordinator{Date_t::fromMillisSinceEpoch(200), 400, 300, Role::kCoordinator};
    auto ignore = _cumulativeMetrics->registerInstanceMetrics(&coordinator);

    {
        BSONObjBuilder bob;
        _reshardingCumulativeMetrics->reportForServerStatus(&bob);
        auto report = bob.done();
        ASSERT_EQ(report.getObjectField(kResharding).getIntField("countSucceeded"), 0);
        ASSERT_EQ(report.getObjectField(kResharding).getIntField("countSameKeySucceeded"), 0);
    }

    auto uuidOne = UUID::gen();
    auto uuidTwo = UUID::gen();

    _reshardingCumulativeMetrics->onStarted({.reshardingUUID = uuidOne});
    _reshardingCumulativeMetrics->onStarted(
        {.reshardingUUID = uuidTwo, .isSameKeyResharding = true});

    _reshardingCumulativeMetrics->onSuccess(/*isSameKeyResharding=*/false, uuidOne);
    _reshardingCumulativeMetrics->onSuccess(/*isSameKeyResharding=*/true, uuidTwo);

    {
        BSONObjBuilder bob;
        _reshardingCumulativeMetrics->reportForServerStatus(&bob);
        auto report = bob.done();
        ASSERT_EQ(report.getObjectField(kResharding).getIntField("countSucceeded"), 2);
        ASSERT_EQ(report.getObjectField(kResharding).getIntField("countSameKeySucceeded"), 1);
    }
}

TEST_F(ReshardingCumulativeMetricsTest, ReportContainsFailedCount) {
    ObserverMock coordinator{Date_t::fromMillisSinceEpoch(200), 400, 300, Role::kCoordinator};
    auto ignore = _reshardingCumulativeMetrics->registerInstanceMetrics(&coordinator);

    {
        BSONObjBuilder bob;
        _reshardingCumulativeMetrics->reportForServerStatus(&bob);
        auto report = bob.done();
        ASSERT_EQ(report.getObjectField(kResharding).getIntField("countFailed"), 0);
        ASSERT_EQ(report.getObjectField(kResharding).getIntField("countSameKeyFailed"), 0);
    }

    auto uuidOne = UUID::gen();
    auto uuidTwo = UUID::gen();

    _reshardingCumulativeMetrics->onStarted({.reshardingUUID = uuidOne});
    _reshardingCumulativeMetrics->onStarted(
        {.reshardingUUID = uuidTwo, .isSameKeyResharding = true});

    _reshardingCumulativeMetrics->onFailure(/*isSameKeyResharding=*/false, uuidOne);
    _reshardingCumulativeMetrics->onFailure(/*isSameKeyResharding=*/true, uuidTwo);

    {
        BSONObjBuilder bob;
        _reshardingCumulativeMetrics->reportForServerStatus(&bob);
        auto report = bob.done();
        ASSERT_EQ(report.getObjectField(kResharding).getIntField("countFailed"), 2);
        ASSERT_EQ(report.getObjectField(kResharding).getIntField("countSameKeyFailed"), 1);
    }
}

TEST_F(ReshardingCumulativeMetricsTest, ReportContainsCanceledCount) {
    ObserverMock coordinator{Date_t::fromMillisSinceEpoch(200), 400, 300, Role::kCoordinator};
    auto ignore = _reshardingCumulativeMetrics->registerInstanceMetrics(&coordinator);

    {
        BSONObjBuilder bob;
        _reshardingCumulativeMetrics->reportForServerStatus(&bob);
        auto report = bob.done();
        ASSERT_EQ(report.getObjectField(kResharding).getIntField("countCanceled"), 0);
        ASSERT_EQ(report.getObjectField(kResharding).getIntField("countSameKeyCanceled"), 0);
    }

    auto uuidOne = UUID::gen();
    auto uuidTwo = UUID::gen();

    _reshardingCumulativeMetrics->onStarted({.reshardingUUID = uuidOne});
    _reshardingCumulativeMetrics->onStarted(
        {.reshardingUUID = uuidTwo, .isSameKeyResharding = true});

    _reshardingCumulativeMetrics->onCanceled(/*isSameKeyResharding=*/false, uuidOne);
    _reshardingCumulativeMetrics->onCanceled(/*isSameKeyResharding=*/true, uuidTwo);

    {
        BSONObjBuilder bob;
        _reshardingCumulativeMetrics->reportForServerStatus(&bob);
        auto report = bob.done();
        ASSERT_EQ(report.getObjectField(kResharding).getIntField("countCanceled"), 2);
        ASSERT_EQ(report.getObjectField(kResharding).getIntField("countSameKeyCanceled"), 1);
    }
}

TEST_F(ReshardingCumulativeMetricsTest, RepeatedCallsToOnStartedDoesNotIncrementCount) {
    ObserverMock coordinator{Date_t::fromMillisSinceEpoch(200), 400, 300, Role::kCoordinator};
    auto ignore = _reshardingCumulativeMetrics->registerInstanceMetrics(&coordinator);

    {
        BSONObjBuilder bob;
        _reshardingCumulativeMetrics->reportForServerStatus(&bob);
        auto report = bob.done();
        ASSERT_EQ(report.getObjectField(kResharding).getIntField("countStarted"), 0);
    }

    auto uuid = UUID::gen();

    _reshardingCumulativeMetrics->onStarted({.reshardingUUID = uuid, .isSameKeyResharding = true});
    _reshardingCumulativeMetrics->onStarted({.reshardingUUID = uuid, .isSameKeyResharding = true});

    {
        BSONObjBuilder bob;
        _reshardingCumulativeMetrics->reportForServerStatus(&bob);
        auto report = bob.done();
        ASSERT_EQ(report.getObjectField(kResharding).getIntField("countStarted"), 1);
    }
}

TEST_F(ReshardingCumulativeMetricsTest, RepeatedCallsToOnFailedDoesNotIncrementCount) {
    ObserverMock coordinator{Date_t::fromMillisSinceEpoch(200), 400, 300, Role::kCoordinator};
    auto ignore = _reshardingCumulativeMetrics->registerInstanceMetrics(&coordinator);

    {
        BSONObjBuilder bob;
        _reshardingCumulativeMetrics->reportForServerStatus(&bob);
        auto report = bob.done();
        ASSERT_EQ(report.getObjectField(kResharding).getIntField("countFailed"), 0);
    }

    auto uuid = UUID::gen();

    _reshardingCumulativeMetrics->onStarted({.reshardingUUID = uuid, .isSameKeyResharding = true});

    _reshardingCumulativeMetrics->onFailure(/*isSameKeyResharding=*/true, uuid);
    _reshardingCumulativeMetrics->onFailure(/*isSameKeyResharding=*/true, uuid);

    {
        BSONObjBuilder bob;
        _reshardingCumulativeMetrics->reportForServerStatus(&bob);
        auto report = bob.done();
        ASSERT_EQ(report.getObjectField(kResharding).getIntField("countFailed"), 1);
    }
}

TEST_F(ReshardingCumulativeMetricsTest, RepeatedCallsToOnSuccessDoesNotIncrementCount) {
    ObserverMock coordinator{Date_t::fromMillisSinceEpoch(200), 400, 300, Role::kCoordinator};
    auto ignore = _reshardingCumulativeMetrics->registerInstanceMetrics(&coordinator);

    {
        BSONObjBuilder bob;
        _reshardingCumulativeMetrics->reportForServerStatus(&bob);
        auto report = bob.done();
        ASSERT_EQ(report.getObjectField(kResharding).getIntField("countSucceeded"), 0);
    }

    auto uuid = UUID::gen();

    _reshardingCumulativeMetrics->onStarted({.reshardingUUID = uuid, .isSameKeyResharding = true});

    _reshardingCumulativeMetrics->onSuccess(/*isSameKeyResharding=*/true, uuid);
    _reshardingCumulativeMetrics->onSuccess(/*isSameKeyResharding=*/true, uuid);

    {
        BSONObjBuilder bob;
        _reshardingCumulativeMetrics->reportForServerStatus(&bob);
        auto report = bob.done();
        ASSERT_EQ(report.getObjectField(kResharding).getIntField("countSucceeded"), 1);
    }
}

TEST_F(ReshardingCumulativeMetricsTest, RepeatedCallsToOnCanceledDoesNotIncrementCount) {
    ObserverMock coordinator{Date_t::fromMillisSinceEpoch(200), 400, 300, Role::kCoordinator};
    auto ignore = _reshardingCumulativeMetrics->registerInstanceMetrics(&coordinator);

    {
        BSONObjBuilder bob;
        _reshardingCumulativeMetrics->reportForServerStatus(&bob);
        auto report = bob.done();
        ASSERT_EQ(report.getObjectField(kResharding).getIntField("countCanceled"), 0);
    }

    auto uuid = UUID::gen();

    _reshardingCumulativeMetrics->onStarted({.reshardingUUID = uuid, .isSameKeyResharding = true});

    _reshardingCumulativeMetrics->onCanceled(/*isSameKeyResharding=*/true, uuid);
    _reshardingCumulativeMetrics->onCanceled(/*isSameKeyResharding=*/true, uuid);

    {
        BSONObjBuilder bob;
        _reshardingCumulativeMetrics->reportForServerStatus(&bob);
        auto report = bob.done();
        ASSERT_EQ(report.getObjectField(kResharding).getIntField("countCanceled"), 1);
    }
}

TEST_F(ReshardingCumulativeMetricsTest, AddAndRemoveMetrics) {
    auto deregister = _cumulativeMetrics->registerInstanceMetrics(getOldestObserver());
    ASSERT_EQ(_cumulativeMetrics->getObservedMetricsCount(), 1);
    deregister.reset();
    ASSERT_EQ(_cumulativeMetrics->getObservedMetricsCount(), 0);
}

TEST_F(ReshardingCumulativeMetricsTest, MetricsReportsOldestWhenInsertedFirst) {
    auto deregisterOldest = _cumulativeMetrics->registerInstanceMetrics(getOldestObserver());
    auto deregisterYoungest = _cumulativeMetrics->registerInstanceMetrics(getYoungestObserver());
    ASSERT_EQ(_cumulativeMetrics->getOldestOperationHighEstimateRemainingTimeMillis(
                  ObserverMock::kDefaultRole),
              kOldestTimeLeft);
}

TEST_F(ReshardingCumulativeMetricsTest, MetricsReportsOldestWhenInsertedLast) {
    auto deregisterYoungest = _cumulativeMetrics->registerInstanceMetrics(getYoungestObserver());
    auto deregisterOldest = _cumulativeMetrics->registerInstanceMetrics(getOldestObserver());
    ASSERT_EQ(_cumulativeMetrics->getOldestOperationHighEstimateRemainingTimeMillis(
                  ObserverMock::kDefaultRole),
              kOldestTimeLeft);
}

TEST_F(ReshardingCumulativeMetricsTest, NoServerStatusWhenNeverUsed) {
    BSONObjBuilder bob;
    _cumulativeMetrics->reportForServerStatus(&bob);
    auto report = bob.done();
    ASSERT_BSONOBJ_EQ(report, BSONObj());
}

TEST_F(ReshardingCumulativeMetricsTest, RemainingTimeReportsMinusOneWhenEmpty) {
    ASSERT_EQ(_cumulativeMetrics->getObservedMetricsCount(), 0);
    ASSERT_EQ(_cumulativeMetrics->getOldestOperationHighEstimateRemainingTimeMillis(
                  ObserverMock::kDefaultRole),
              -1);
}

TEST_F(ReshardingCumulativeMetricsTest, UpdatesOldestWhenOldestIsRemoved) {
    auto deregisterYoungest = _cumulativeMetrics->registerInstanceMetrics(getYoungestObserver());
    auto deregisterOldest = _cumulativeMetrics->registerInstanceMetrics(getOldestObserver());
    ASSERT_EQ(_cumulativeMetrics->getOldestOperationHighEstimateRemainingTimeMillis(
                  ObserverMock::kDefaultRole),
              kOldestTimeLeft);
    deregisterOldest.reset();
    ASSERT_EQ(_cumulativeMetrics->getOldestOperationHighEstimateRemainingTimeMillis(
                  ObserverMock::kDefaultRole),
              kYoungestTimeLeft);
}

TEST_F(ReshardingCumulativeMetricsTest, InsertsTwoWithSameStartTime) {
    auto deregisterOldest = _cumulativeMetrics->registerInstanceMetrics(getOldestObserver());
    ObserverMock sameAsOldest{kOldestTime, kOldestTimeLeft};
    auto deregisterOldest2 = _cumulativeMetrics->registerInstanceMetrics(&sameAsOldest);
    ASSERT_EQ(_cumulativeMetrics->getObservedMetricsCount(), 2);
    ASSERT_EQ(_cumulativeMetrics->getOldestOperationHighEstimateRemainingTimeMillis(
                  ObserverMock::kDefaultRole),
              kOldestTimeLeft);
}

TEST_F(ReshardingCumulativeMetricsTest, StillReportsOldestAfterRandomOperations) {
    doRandomOperationsTest<ScopedObserverMock>();
}

TEST_F(ReshardingCumulativeMetricsTest, StillReportsOldestAfterRandomOperationsMultithreaded) {
    doRandomOperationsMultithreadedTest<ScopedObserverMock>();
}

TEST_F(ReshardingCumulativeMetricsTest, ReportsOldestByRole) {
    auto& metrics = _cumulativeMetrics;
    ObserverMock oldDonor{Date_t::fromMillisSinceEpoch(100), 100, 100, Role::kDonor};
    ObserverMock youngDonor{Date_t::fromMillisSinceEpoch(200), 200, 200, Role::kDonor};
    ObserverMock oldRecipient{Date_t::fromMillisSinceEpoch(300), 300, 300, Role::kRecipient};
    ObserverMock youngRecipient{Date_t::fromMillisSinceEpoch(400), 400, 400, Role::kRecipient};
    auto removeOldD = metrics->registerInstanceMetrics(&oldDonor);
    auto removeYoungD = metrics->registerInstanceMetrics(&youngDonor);
    auto removeOldR = metrics->registerInstanceMetrics(&oldRecipient);
    auto removeYoungR = metrics->registerInstanceMetrics(&youngRecipient);

    ASSERT_EQ(metrics->getObservedMetricsCount(), 4);
    ASSERT_EQ(metrics->getObservedMetricsCount(Role::kDonor), 2);
    ASSERT_EQ(metrics->getObservedMetricsCount(Role::kRecipient), 2);
    ASSERT_EQ(metrics->getOldestOperationHighEstimateRemainingTimeMillis(Role::kDonor), 100);
    ASSERT_EQ(metrics->getOldestOperationHighEstimateRemainingTimeMillis(Role::kRecipient), 300);
    removeOldD.reset();
    ASSERT_EQ(metrics->getObservedMetricsCount(), 3);
    ASSERT_EQ(metrics->getObservedMetricsCount(Role::kDonor), 1);
    ASSERT_EQ(metrics->getOldestOperationHighEstimateRemainingTimeMillis(Role::kDonor), 200);
    removeOldR.reset();
    ASSERT_EQ(metrics->getObservedMetricsCount(), 2);
    ASSERT_EQ(metrics->getObservedMetricsCount(Role::kRecipient), 1);
    ASSERT_EQ(metrics->getOldestOperationHighEstimateRemainingTimeMillis(Role::kRecipient), 400);
}

TEST_F(ReshardingCumulativeMetricsTest, ReportContainsTimeEstimates) {
    ObserverMock recipient{Date_t::fromMillisSinceEpoch(100), 100, 100, Role::kRecipient};
    ObserverMock coordinator{Date_t::fromMillisSinceEpoch(200), 400, 300, Role::kCoordinator};
    auto recipientObserver = _cumulativeMetrics->registerInstanceMetrics(&recipient);
    auto coordinatorObserver = _cumulativeMetrics->registerInstanceMetrics(&coordinator);

    BSONObjBuilder bob;
    _cumulativeMetrics->reportForServerStatus(&bob);
    auto report = bob.done();
    auto section = report.getObjectField(kResharding).getObjectField("oldestActive");
    ASSERT_EQ(section.getIntField("recipientRemainingOperationTimeEstimatedMillis"), 100);
    ASSERT_EQ(
        section.getIntField("coordinatorAllShardsHighestRemainingOperationTimeEstimatedMillis"),
        400);
    ASSERT_EQ(
        section.getIntField("coordinatorAllShardsLowestRemainingOperationTimeEstimatedMillis"),
        300);
}

TEST_F(ReshardingCumulativeMetricsTest, ReportContainsLastChunkImbalanceCount) {
    ObserverMock coordinator{Date_t::fromMillisSinceEpoch(200), 400, 300, Role::kCoordinator};
    auto ignore = _cumulativeMetrics->registerInstanceMetrics(&coordinator);

    {
        BSONObjBuilder bob;
        _cumulativeMetrics->reportForServerStatus(&bob);
        auto report = bob.done();
        ASSERT_EQ(report.getObjectField(kResharding).getIntField("lastOpEndingChunkImbalance"), 0);
    }

    _cumulativeMetrics->setLastOpEndingChunkImbalance(111);

    {
        BSONObjBuilder bob;
        _cumulativeMetrics->reportForServerStatus(&bob);
        auto report = bob.done();
        ASSERT_EQ(report.getObjectField(kResharding).getIntField("lastOpEndingChunkImbalance"),
                  111);
    }

    _cumulativeMetrics->setLastOpEndingChunkImbalance(777);

    {
        BSONObjBuilder bob;
        _cumulativeMetrics->reportForServerStatus(&bob);
        auto report = bob.done();
        ASSERT_EQ(report.getObjectField(kResharding).getIntField("lastOpEndingChunkImbalance"),
                  777);
    }
}

TEST_F(ReshardingCumulativeMetricsTest, ReportContainsInsertsDuringCloning) {
    ObserverMock recipient{Date_t::fromMillisSinceEpoch(100), 100, 100, Role::kRecipient};
    auto ignore = _cumulativeMetrics->registerInstanceMetrics(&recipient);

    auto latencies = getCumulativeMetricsReportForSection(kLatencies);
    ASSERT_EQ(latencies.getIntField("collectionCloningTotalLocalInserts"), 0);
    ASSERT_EQ(latencies.getIntField("collectionCloningTotalLocalInsertTimeMillis"), 0);

    auto active = getCumulativeMetricsReportForSection(kActive);
    ASSERT_EQ(active.getIntField("documentsCopied"), 0);
    ASSERT_EQ(active.getIntField("bytesCopied"), 0);

    _cumulativeMetrics->onInsertsDuringCloning(140, 20763, Milliseconds(15));

    latencies = getCumulativeMetricsReportForSection(kLatencies);
    ASSERT_EQ(latencies.getIntField("collectionCloningTotalLocalInserts"), 1);
    ASSERT_EQ(latencies.getIntField("collectionCloningTotalLocalInsertTimeMillis"), 15);

    active = getCumulativeMetricsReportForSection(kActive);
    ASSERT_EQ(active.getIntField("documentsCopied"), 140);
    ASSERT_EQ(active.getIntField("bytesCopied"), 20763);
}

TEST_F(ReshardingCumulativeMetricsTest, ReportContainsReadDuringCriticalSection) {
    ObserverMock donor{Date_t::fromMillisSinceEpoch(200), 400, 300, Role::kDonor};
    auto ignore = _cumulativeMetrics->registerInstanceMetrics(&donor);

    auto active = getCumulativeMetricsReportForSection(kActive);
    ASSERT_EQ(active.getIntField("countReadsDuringCriticalSection"), 0);

    _cumulativeMetrics->onReadDuringCriticalSection();

    active = getCumulativeMetricsReportForSection(kActive);
    ASSERT_EQ(active.getIntField("countReadsDuringCriticalSection"), 1);
}

TEST_F(ReshardingCumulativeMetricsTest, ReportContainsWriteDuringCriticalSection) {
    ObserverMock donor{Date_t::fromMillisSinceEpoch(200), 400, 300, Role::kDonor};
    auto ignore = _cumulativeMetrics->registerInstanceMetrics(&donor);

    auto active = getCumulativeMetricsReportForSection(kActive);
    ASSERT_EQ(active.getIntField("countWritesDuringCriticalSection"), 0);

    _cumulativeMetrics->onWriteDuringCriticalSection();

    active = getCumulativeMetricsReportForSection(kActive);
    ASSERT_EQ(active.getIntField("countWritesDuringCriticalSection"), 1);
}

TEST_F(ReshardingCumulativeMetricsTest, ReportContainsWriteToStashedCollection) {
    ObserverMock recipient{Date_t::fromMillisSinceEpoch(200), 400, 300, Role::kRecipient};
    auto ignore = _cumulativeMetrics->registerInstanceMetrics(&recipient);

    auto active = getCumulativeMetricsReportForSection(kActive);
    ASSERT_EQ(active.getIntField("countWritesToStashCollections"), 0);

    _cumulativeMetrics->onWriteToStashedCollections();

    active = getCumulativeMetricsReportForSection(kActive);
    ASSERT_EQ(active.getIntField("countWritesToStashCollections"), 1);
}

TEST_F(ReshardingCumulativeMetricsTest, ReportContainsBatchRetrievedDuringCloning) {
    ObserverMock recipient{Date_t::fromMillisSinceEpoch(100), 100, 100, Role::kRecipient};
    auto ignore = _cumulativeMetrics->registerInstanceMetrics(&recipient);

    auto latencies = getCumulativeMetricsReportForSection(kLatencies);
    ASSERT_EQ(latencies.getIntField("collectionCloningTotalRemoteBatchesRetrieved"), 0);
    ASSERT_EQ(latencies.getIntField("collectionCloningTotalRemoteBatchRetrievalTimeMillis"), 0);

    _cumulativeMetrics->onCloningRemoteBatchRetrieval(Milliseconds(19));

    latencies = getCumulativeMetricsReportForSection(kLatencies);
    ASSERT_EQ(latencies.getIntField("collectionCloningTotalRemoteBatchesRetrieved"), 1);
    ASSERT_EQ(latencies.getIntField("collectionCloningTotalRemoteBatchRetrievalTimeMillis"), 19);
}

TEST_F(ReshardingCumulativeMetricsTest, OldestActiveContainsDiagnosticMetricDefaults) {
    // When no operations are active, all diagnostic fields should be -1.
    ObserverMock coordinator{Date_t::fromMillisSinceEpoch(200), 400, 300, Role::kCoordinator};
    auto ignore = _cumulativeMetrics->registerInstanceMetrics(&coordinator);

    BSONObjBuilder bob;
    _cumulativeMetrics->reportForServerStatus(&bob);
    auto report = bob.done();
    auto section = report.getObjectField(kResharding).getObjectField("oldestActive");

    // Coordinator fields come from ObserverMock which returns defaults.
    ASSERT_EQ(section.getField("coordinatorVerificationPreApplyingTimeElapsedMillis").Long(), -1);
    ASSERT_EQ(section.getField("coordinatorVerificationPreCommitTimeElapsedMillis").Long(), -1);

    // Donor/recipient have no active operations, so defaults should be present.
    ASSERT_EQ(section.getField("donorChangeStreamMonitorLagMillis").Long(), -1);
    ASSERT_EQ(section.getField("donorBlockingWritesToMonitorCompletionMillis").Long(), -1);
    ASSERT_EQ(section.getField("donorChangeStreamMonitorTotalTimeElapsedMillis").Long(), -1);
    ASSERT_EQ(section.getField("recipientChangeStreamMonitorLagMillis").Long(), -1);
    ASSERT_EQ(section.getField("recipientStrictConsistencyToMonitorCompletionMillis").Long(), -1);
    ASSERT_EQ(section.getField("recipientChangeStreamMonitorTotalTimeElapsedMillis").Long(), -1);
}

TEST_F(ReshardingCumulativeMetricsTest, ReportContainsSearchIndexAbortCount) {
    ObserverMock coordinator{Date_t::fromMillisSinceEpoch(200), 400, 300, Role::kCoordinator};
    auto ignore = _reshardingCumulativeMetrics->registerInstanceMetrics(&coordinator);

    ASSERT_EQ(getCumulativeMetricsReportForSection(kRoot).getIntField("countSearchIndexAborts"), 0);

    _reshardingCumulativeMetrics->onSearchIndexAbort();

    ASSERT_EQ(getCumulativeMetricsReportForSection(kRoot).getIntField("countSearchIndexAborts"), 1);
}

TEST_F(ReshardingCumulativeMetricsTest, OldestActiveContainsDiagnosticMetricsNoActiveOps) {
    // When _shouldReportMetrics is true but no observers registered for some roles,
    // those roles get defaults. Register a coordinator to trigger reporting.
    ObserverMock coordinator{Date_t::fromMillisSinceEpoch(200), 400, 300, Role::kCoordinator};
    auto coordObs = _cumulativeMetrics->registerInstanceMetrics(&coordinator);
    // Deregister so no observers remain — but _shouldReportMetrics stays true.
    coordObs.reset();

    _cumulativeMetrics->onStarted({.reshardingUUID = UUID::gen()});

    BSONObjBuilder bob;
    _cumulativeMetrics->reportForServerStatus(&bob);
    auto report = bob.done();
    auto section = report.getObjectField(kResharding).getObjectField("oldestActive");

    // All roles should have defaults since no observers are registered.
    ASSERT_EQ(section.getField("coordinatorVerificationPreApplyingTimeElapsedMillis").Long(), -1);
    ASSERT_EQ(section.getField("donorChangeStreamMonitorLagMillis").Long(), -1);
    ASSERT_EQ(section.getField("recipientChangeStreamMonitorLagMillis").Long(), -1);
}

TEST_F(ReshardingCumulativeMetricsTest, ReportContainsPreApplyVerificationCounts) {
    ObserverMock coordinator{Date_t::fromMillisSinceEpoch(200), 400, 300, Role::kCoordinator};
    auto ignore = _reshardingCumulativeMetrics->registerInstanceMetrics(&coordinator);

    auto before = getCumulativeMetricsReportForSection(kRoot);
    ASSERT_EQ(before.getIntField("countPreApplyVerificationSucceeded"), 0);
    ASSERT_EQ(before.getIntField("countPreApplyVerificationFailed"), 0);
    ASSERT_EQ(before.getIntField("countPreApplyVerificationSkipped"), 0);
    ASSERT_EQ(before.getIntField("countPreApplyVerificationTimedOut"), 0);
    ASSERT_EQ(before.getIntField("countPreApplyVerificationRetried"), 0);

    _reshardingCumulativeMetrics->onPreApplyVerificationSuccess();
    _reshardingCumulativeMetrics->onPreApplyVerificationFailure();
    _reshardingCumulativeMetrics->onPreApplyVerificationSkipped();
    _reshardingCumulativeMetrics->onPreApplyVerificationTimedOut();
    _reshardingCumulativeMetrics->onPreApplyVerificationRetry();

    auto after = getCumulativeMetricsReportForSection(kRoot);
    ASSERT_EQ(after.getIntField("countPreApplyVerificationSucceeded"), 1);
    ASSERT_EQ(after.getIntField("countPreApplyVerificationFailed"), 1);
    ASSERT_EQ(after.getIntField("countPreApplyVerificationSkipped"), 1);
    ASSERT_EQ(after.getIntField("countPreApplyVerificationTimedOut"), 1);
    ASSERT_EQ(after.getIntField("countPreApplyVerificationRetried"), 1);
}

TEST_F(ReshardingCumulativeMetricsTest, ReportContainsPreCommitVerificationCounts) {
    ObserverMock coordinator{Date_t::fromMillisSinceEpoch(200), 400, 300, Role::kCoordinator};
    auto ignore = _reshardingCumulativeMetrics->registerInstanceMetrics(&coordinator);

    auto before = getCumulativeMetricsReportForSection(kRoot);
    ASSERT_EQ(before.getIntField("countPreCommitVerificationSucceeded"), 0);
    ASSERT_EQ(before.getIntField("countPreCommitVerificationFailed"), 0);
    ASSERT_EQ(before.getIntField("countPreCommitVerificationSkipped"), 0);
    ASSERT_EQ(before.getIntField("countPreCommitVerificationTimedOut"), 0);
    ASSERT_EQ(before.getIntField("countPreCommitDonorVerificationRetried"), 0);
    ASSERT_EQ(before.getIntField("countPreCommitRecipientVerificationRetried"), 0);

    _reshardingCumulativeMetrics->onPreCommitVerificationSuccess();
    _reshardingCumulativeMetrics->onPreCommitVerificationFailure();
    _reshardingCumulativeMetrics->onPreCommitVerificationSkipped();
    _reshardingCumulativeMetrics->onPreCommitVerificationTimedOut();
    _reshardingCumulativeMetrics->onPreCommitDonorVerificationRetry();
    _reshardingCumulativeMetrics->onPreCommitRecipientVerificationRetry();

    auto after = getCumulativeMetricsReportForSection(kRoot);
    ASSERT_EQ(after.getIntField("countPreCommitVerificationSucceeded"), 1);
    ASSERT_EQ(after.getIntField("countPreCommitVerificationFailed"), 1);
    ASSERT_EQ(after.getIntField("countPreCommitVerificationSkipped"), 1);
    ASSERT_EQ(after.getIntField("countPreCommitVerificationTimedOut"), 1);
    ASSERT_EQ(after.getIntField("countPreCommitDonorVerificationRetried"), 1);
    ASSERT_EQ(after.getIntField("countPreCommitRecipientVerificationRetried"), 1);
}

TEST_F(ReshardingCumulativeMetricsTest, ReportContainsZoneCounters) {
    ObserverMock coordinator{Date_t::fromMillisSinceEpoch(200), 400, 300, Role::kCoordinator};
    auto ignore = _reshardingCumulativeMetrics->registerInstanceMetrics(&coordinator);

    // Asserts both counters against the current serverStatus report.
    auto assertZoneCounters = [this](int expectedZonesDefined, int expectedPreExistingZones) {
        BSONObjBuilder bob;
        _reshardingCumulativeMetrics->reportForServerStatus(&bob);
        auto resharding = bob.done().getObjectField(kResharding);
        ASSERT_EQ(resharding.getIntField("countWithZonesDefined"), expectedZonesDefined);
        ASSERT_EQ(resharding.getIntField("countWithPreExistingZones"), expectedPreExistingZones);
    };

    // Assert initial state with zero counters.
    assertZoneCounters(0, 0);

    _reshardingCumulativeMetrics->onStarted(
        {.reshardingUUID = UUID::gen(), .hasExplicitZones = true});
    assertZoneCounters(1, 0);

    _reshardingCumulativeMetrics->onStarted(
        {.reshardingUUID = UUID::gen(), .hadPreExistingZones = true});
    assertZoneCounters(1, 1);

    _reshardingCumulativeMetrics->onStarted({.reshardingUUID = UUID::gen()});
    assertZoneCounters(1, 1);

    const ReshardingOperationProperties zonedOnZoned{
        .reshardingUUID = UUID::gen(), .hasExplicitZones = true, .hadPreExistingZones = true};
    _reshardingCumulativeMetrics->onStarted(zonedOnZoned);
    assertZoneCounters(2, 2);

    // The same operation started again should not increment the zone counters.
    _reshardingCumulativeMetrics->onStarted(zonedOnZoned);
    assertZoneCounters(2, 2);
}

}  // namespace
}  // namespace mongo
