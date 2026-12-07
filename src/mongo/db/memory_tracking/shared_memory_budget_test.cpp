// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/memory_tracking/shared_memory_budget.h"

#include "mongo/unittest/unittest.h"

#include <thread>
#include <utility>
#include <vector>

namespace mongo {
namespace {

TEST(SharedMemoryBudgetTest, FullBytesAreKeptApartFromUniqueBytes) {
    auto budget = SharedMemoryBudget::create(1000);

    // The full bytes take no part in the limit or the peak, and move without the unique bytes.
    budget->sync(160, 100);
    ASSERT_EQ(budget->inUseUniqueMemoryBytes(), 100);
    ASSERT_EQ(budget->inUseFullMemoryBytes(), 160);
    ASSERT_EQ(budget->peakTrackedMemoryBytes(), 100);
    ASSERT_TRUE(budget->withinMemoryLimit());

    budget->sync(5000, 0);
    ASSERT_EQ(budget->inUseUniqueMemoryBytes(), 100);
    ASSERT_EQ(budget->inUseFullMemoryBytes(), 5160);
    ASSERT_TRUE(budget->withinMemoryLimit());

    // The single-argument form moves both by the same amount.
    budget->sync(-100);
    ASSERT_EQ(budget->inUseUniqueMemoryBytes(), 0);
    ASSERT_EQ(budget->inUseFullMemoryBytes(), 5060);
}

TEST(SharedMemoryBudgetTest, SyncAddsSignedChangesAndKeepsPeak) {
    auto budget = SharedMemoryBudget::create(1000);
    ASSERT_EQ(budget->inUseUniqueMemoryBytes(), 0);
    ASSERT_EQ(budget->peakTrackedMemoryBytes(), 0);

    budget->sync(100);
    budget->sync(50);
    ASSERT_EQ(budget->inUseUniqueMemoryBytes(), 150);
    ASSERT_EQ(budget->peakTrackedMemoryBytes(), 150);

    // A release lowers the total and leaves the peak where it was.
    budget->sync(-120);
    ASSERT_EQ(budget->inUseUniqueMemoryBytes(), 30);
    ASSERT_EQ(budget->peakTrackedMemoryBytes(), 150);

    // A zero change is a no-op.
    budget->sync(0);
    ASSERT_EQ(budget->inUseUniqueMemoryBytes(), 30);
    ASSERT_EQ(budget->peakTrackedMemoryBytes(), 150);
}

TEST(SharedMemoryBudgetTest, ReportsItsLimit) {
    auto budget = SharedMemoryBudget::create(1000);
    ASSERT_EQ(budget->maxAllowedMemoryUsageBytes(), 1000);
}

TEST(SharedMemoryBudgetTest, GoingOverTheLimitAndBackUnderIsNotRemembered) {
    auto budget = SharedMemoryBudget::create(100);

    // Exactly at the limit is within it.
    budget->sync(100);
    ASSERT_TRUE(budget->withinMemoryLimit());

    // Over the limit, a stage may answer by spilling.
    budget->sync(1);
    ASSERT_FALSE(budget->withinMemoryLimit());
    ASSERT_LT(budget->remainingMemoryUsageBytes(), 0);

    // The spill takes the total back under the limit, and the operation carries on.
    budget->sync(-101);
    ASSERT_TRUE(budget->withinMemoryLimit());
    ASSERT_GT(budget->remainingMemoryUsageBytes(), 0);
}

TEST(SharedMemoryBudgetTest, ReleaseNeverTakesTheTotalOverTheLimit) {
    auto budget = SharedMemoryBudget::create(100);

    // Transiently negative when a release syncs before its charge: still within the limit.
    budget->sync(-500);
    ASSERT_EQ(budget->inUseUniqueMemoryBytes(), -500);
    ASSERT_TRUE(budget->withinMemoryLimit());
    budget->sync(500);
    ASSERT_TRUE(budget->withinMemoryLimit());
}

TEST(SharedMemoryBudgetTest, ReleaseLeaseReportsTheLeasesLeft) {
    auto budget = SharedMemoryBudget::create(100);
    budget->addLease();
    budget->addLease();
    budget->addLease();

    ASSERT_EQ(budget->releaseLease(), 2);
    ASSERT_EQ(budget->releaseLease(), 1);
    // Zero left means it was the last lease.
    ASSERT_EQ(budget->releaseLease(), 0);

    // A budget can be leased again after it has been fully released.
    budget->addLease();
    ASSERT_EQ(budget->releaseLease(), 0);
}

TEST(SharedMemoryBudgetTest, ReleasingMoreLeasesThanWereTakenReportsItWithoutThrowing) {
    auto budget = SharedMemoryBudget::create(100);
    ASSERT_EQ(budget->releaseLease(), -1);
}

TEST(SharedMemoryBudgetTest, WithinMemoryLimitFollowsTheLiveTotal) {
    auto budget = SharedMemoryBudget::create(100);
    ASSERT_TRUE(budget->withinMemoryLimit());
    ASSERT_EQ(budget->remainingMemoryUsageBytes(), 100);

    // Exactly at the limit is within it.
    budget->sync(100);
    ASSERT_TRUE(budget->withinMemoryLimit());
    ASSERT_EQ(budget->remainingMemoryUsageBytes(), 0);

    budget->sync(-30);
    ASSERT_TRUE(budget->withinMemoryLimit());
    ASSERT_EQ(budget->remainingMemoryUsageBytes(), 30);
}

TEST(SharedMemoryBudgetTest, SyncChunkSizeIsKeptAndClampedToAtLeastOne) {
    ASSERT_EQ(SharedMemoryBudget::create(100)->syncChunkSize(), 1);
    ASSERT_EQ(SharedMemoryBudget::create(100, 1, 4096)->syncChunkSize(), 4096);
    ASSERT_EQ(SharedMemoryBudget::create(100, 1, 0)->syncChunkSize(), 1);
    ASSERT_EQ(SharedMemoryBudget::create(100, 1, -5)->syncChunkSize(), 1);
}

/**
 * The budget reports the operation's total in chunks of the CurOp chunk, and at once when it falls
 * below the last reported boundary or returns to zero, whichever thread moved it.
 */
TEST(SharedMemoryBudgetTest, ReportsTheOperationTotalInChunks) {
    auto budget = SharedMemoryBudget::create(int64_t{1} << 40, 1000);
    std::vector<std::pair<int64_t, int64_t>> reports;
    budget->setReporter([&](int64_t inUse, int64_t peak) { reports.emplace_back(inUse, peak); });

    // Below a chunk, from nothing reported yet: no report.
    budget->sync(400);
    budget->sync(500);
    ASSERT_TRUE(reports.empty());

    // The second sync takes the total to a chunk: reported, though neither change was one.
    budget->sync(300);
    ASSERT_EQ(reports.size(), 1u);
    ASSERT_EQ(reports.back().first, 1200);
    ASSERT_EQ(reports.back().second, 1200);

    // Within the chunk the boundary (1000) was set at, up or down: no report.
    budget->sync(700);
    budget->sync(-800);
    ASSERT_EQ(reports.size(), 1u);

    // A full chunk above the boundary is reported; the boundary is now 2000.
    budget->sync(900);
    ASSERT_EQ(reports.size(), 2u);
    ASSERT_EQ(reports.back().first, 2000);

    // Below the boundary at once, by however little.
    budget->sync(-1);
    ASSERT_EQ(reports.size(), 3u);
    ASSERT_EQ(reports.back().first, 1999);
    ASSERT_EQ(reports.back().second, 2000);

    // Returning to zero is always reported.
    budget->sync(-1999);
    ASSERT_EQ(reports.size(), 4u);
    ASSERT_EQ(reports.back().first, 0);

    // And from zero nothing is reported until a chunk, as before the first report.
    budget->sync(999);
    ASSERT_EQ(reports.size(), 4u);
}

/**
 * A total transiently below zero is shown as zero and reported as a return to it.
 */
TEST(SharedMemoryBudgetTest, ReportsANegativeTotalAsZero) {
    auto budget = SharedMemoryBudget::create(int64_t{1} << 40, 100);
    std::vector<int64_t> reports;
    budget->setReporter([&](int64_t inUse, int64_t) { reports.push_back(inUse); });

    budget->sync(250);
    ASSERT_EQ(reports, (std::vector<int64_t>{250}));
    budget->sync(-300);
    ASSERT_EQ(budget->inUseUniqueMemoryBytes(), -50);
    ASSERT_EQ(reports, (std::vector<int64_t>{250, 0}));
}

/**
 * Without a reporter nothing is reported and the boundary stays; a forced report brings the new
 * reporter up to date.
 */
TEST(SharedMemoryBudgetTest, NothingIsReportedWithoutAReporterAndReportNowRestartsTheChunks) {
    auto budget = SharedMemoryBudget::create(int64_t{1} << 40, 1000);
    budget->sync(5000);

    std::vector<std::pair<int64_t, int64_t>> reports;
    budget->setReporter([&](int64_t inUse, int64_t peak) { reports.emplace_back(inUse, peak); });
    // Setting a reporter does not report by itself.
    ASSERT_TRUE(reports.empty());

    budget->reportNow();
    ASSERT_EQ(reports.size(), 1u);
    ASSERT_EQ(reports.back().first, 5000);

    // Chunks are counted from the forced report.
    budget->sync(999);
    ASSERT_EQ(reports.size(), 1u);
    budget->sync(1);
    ASSERT_EQ(reports.size(), 2u);
    ASSERT_EQ(reports.back().first, 6000);

    // Removed, the reporter is not called, and a forced report does nothing.
    budget->setReporter(nullptr);
    budget->sync(-6000);
    budget->reportNow();
    ASSERT_EQ(reports.size(), 2u);
}

TEST(SharedMemoryBudgetTest, ConcurrentSyncsAreNotLost) {
    constexpr int kThreads = 8;
    constexpr int kRounds = 10000;
    // Far above anything the threads reach.
    auto budget = SharedMemoryBudget::create(int64_t{1} << 40);

    std::vector<std::thread> threads;
    for (int i = 0; i < kThreads; i++) {
        threads.emplace_back([&] {
            for (int j = 0; j < kRounds; j++) {
                budget->sync(3);
                budget->sync(-2);
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }

    ASSERT_EQ(budget->inUseUniqueMemoryBytes(), int64_t{kThreads} * kRounds);
    ASSERT_GTE(budget->peakTrackedMemoryBytes(), budget->inUseUniqueMemoryBytes());
    ASSERT_LTE(budget->peakTrackedMemoryBytes(), int64_t{kThreads} * kRounds * 3);
    ASSERT_TRUE(budget->withinMemoryLimit());
}

}  // namespace
}  // namespace mongo
