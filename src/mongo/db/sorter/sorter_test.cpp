// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/base/data_type_endian.h"
#include "mongo/base/error_codes.h"
#include "mongo/bson/util/builder.h"
#include "mongo/config.h"  // IWYU pragma: keep
#include "mongo/db/service_context_d_test_fixture.h"
#include "mongo/db/sorter/sorter_template_defs.h"
#include "mongo/db/sorter/sorter_test_utils.h"
#include "mongo/db/sorter/typed_sorter_test_utils.h"
#include "mongo/db/stats/counters_sort.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/scopeguard.h"

#include <algorithm>
#include <ctime>
#include <fstream>  // IWYU pragma: keep
#include <limits>
#include <memory>
#include <string>
#include <thread>  // IWYU pragma: keep
#include <type_traits>
#include <utility>
#include <vector>

#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/iterator/iterator_facade.hpp>
#include <fmt/format.h>


namespace mongo {
namespace sorter {
namespace {

//
// Tests for Sorter framework internals
//

unittest::TempDir makeSpillDir() {
    auto name = fmt::format("{}_{}", unittest::getSuiteName(), unittest::getTestName());
    std::replace(name.begin(), name.end(), '/', '_');
    std::replace(name.begin(), name.end(), '\\', '_');
    return unittest::TempDir{name};
}

using InMemIterTest = unittest::Test;
using test::ContainerTraits;
using test::FileTraits;
using test::makeFileSpiller;

TEST_F(InMemIterTest, IntermediateMergeChecksInterruptWithOneRemainingRun) {
    class InterruptingChecker final : public SortInterruptChecker {
        void checkForInterrupt() final {
            uasserted(ErrorCodes::Interrupted, "cancel intermediate merge");
        }
    };
    auto spillDir = makeSpillDir();
    SortOptions opts;
    auto spiller = makeFileSpiller(opts, spillDir.path(), nullptr);
    std::vector<IWPair> data;
    for (int i = 0; i < 16384; ++i) {
        data.emplace_back(i, -i);
    }
    spiller->spill(opts, IWSorter::Settings{}, data);
    data.clear();
    data.emplace_back(-1, 1);
    spiller->spill(opts, IWSorter::Settings{}, data);

    InterruptingChecker checker;
    opts.interruptChecker = &checker;
    SorterStats stats(nullptr);
    ASSERT_THROWS_CODE(
        spiller->mergeSpills(opts, IWSorter::Settings{}, stats, IWComparator{}, 1, 2),
        DBException,
        ErrorCodes::Interrupted);
}

TEST_F(InMemIterTest, Empty) {
    EmptyIterator empty;
    sorter::InMemIterator<IntWrapper, IntWrapper, IWComparator> inMem;
    ASSERT_ITERATORS_EQUIVALENT(&inMem, &empty);
}

TEST_F(InMemIterTest, Sorted) {
    static const int zeroUpTo20[] = {0,  1,  2,  3,  4,  5,  6,  7,  8,  9,
                                     10, 11, 12, 13, 14, 15, 16, 17, 18, 19};
    ASSERT_ITERATORS_EQUIVALENT(makeInMemIterator(zeroUpTo20),
                                std::make_shared<IntIterator>(0, 20));
}

TEST_F(InMemIterTest, DoesNoReorderGivenInput) {
    static const int unsorted[] = {6, 3, 7, 4, 0, 9, 5, 7, 1, 8};
    class UnsortedIter : public IWIterator {
    public:
        UnsortedIter() : _pos(0) {}
        bool more() override {
            return _pos < sizeof(unsorted) / sizeof(unsorted[0]);
        }
        IWPair next() override {
            IWPair ret(unsorted[_pos], -unsorted[_pos]);
            _pos++;
            return ret;
        }
        IntWrapper nextWithDeferredValue() override {
            MONGO_UNREACHABLE;
        }
        IntWrapper getDeferredValue() override {
            MONGO_UNREACHABLE;
        }
        const IntWrapper& peek() override {
            MONGO_UNREACHABLE;
        }
        SorterRange getRange() const override {
            MONGO_UNREACHABLE;
        }
        bool spillable() const override {
            return false;
        }
        [[nodiscard]] std::unique_ptr<Iterator<IntWrapper, IntWrapper>> spill(
            const SortOptions& opts,
            const typename Sorter<IntWrapper, IntWrapper>::Settings& settings) override {
            MONGO_UNREACHABLE;
        }
        size_t _pos;
    } unsortedIter;

    ASSERT_ITERATORS_EQUIVALENT(makeInMemIterator(unsorted),
                                static_cast<IWIterator*>(&unsortedIter));
}

TEST_F(InMemIterTest, SpillDoesNotChangeResultAndUpdateStatistics) {
    static const int data[] = {6, 3, 7, 4, 0, 9, 5, 7, 1, 8};

    unittest::TempDir spillDir("InMemIterTests");
    SorterTracker sorterTracker;
    SorterFileStats sorterFileStats(&sorterTracker);
    const SortOptions opts = SortOptions().Tracker(&sorterTracker);
    std::shared_ptr<FileBasedSpiller<IntWrapper, IntWrapper, IWComparator>> spiller =
        std::make_shared<FileBasedSpiller<IntWrapper, IntWrapper, IWComparator>>(
            spillDir.path(),
            &sorterFileStats,
            /*dbName=*/boost::none,
            sorter::kLatestChecksumVersion,
            testSpillingMinAvailableDiskSpaceBytes);

    auto expectedIterator = makeInMemIterator(data, spiller);
    auto iteratorToSpill = makeInMemIterator(data, spiller);
    ASSERT_ITERATORS_EQUIVALENT_FOR_N_STEPS(expectedIterator, iteratorToSpill, 3);

    EXPECT_TRUE(iteratorToSpill->spillable());
    auto spilledIterator = iteratorToSpill->spill(opts, IWSorter::Settings{});
    EXPECT_FALSE(spilledIterator->spillable());
    ASSERT_ITERATORS_EQUIVALENT(expectedIterator, spilledIterator);

    EXPECT_EQ(sorterTracker.spilledRanges.loadRelaxed(), 1);
    EXPECT_EQ(sorterTracker.spilledKeyValuePairs.loadRelaxed(), 7);
    EXPECT_EQ(sorterTracker.bytesSpilledUncompressed.loadRelaxed(), 56);
    EXPECT_LT(sorterTracker.bytesSpilled.loadRelaxed(), 100);
    EXPECT_GT(sorterTracker.bytesSpilled.loadRelaxed(), 0);

    EXPECT_EQ(sorterFileStats.bytesSpilledUncompressed(), 56);
    EXPECT_LT(sorterFileStats.bytesSpilled(), 100);
    EXPECT_GT(sorterFileStats.bytesSpilled(), 0);
}

// One SortedFileWriter is one logical spill, but it flushes its buffer to the file once per
// kSortedFileBufferSize worth of data. The 'query.sort.spillToDisk' counter must count the logical
// spill rather than the individual buffer flushes.
TEST_F(InMemIterTest, SpillLargerThanWriteBufferCountsAsOneSpill) {
    const auto spillDir = makeSpillDir();
    auto writer = FileTraits<>::makeWriter(SortOptions(), spillDir.path());

    const auto spillsBefore = sortCounters.sortSpillsCounter.get();
    const auto bytesBefore = sortCounters.sortSpillBytesCounter.get();

    // The bytes counter only advances when the buffer is flushed, so write until it moves to get
    // exactly one flush, then write one more pair so that done() flushes a second one. Both chunks
    // belong to the same logical spill.
    int i = 0;
    while (sortCounters.sortSpillBytesCounter.get() == bytesBefore) {
        writer->addAlreadySorted(IntWrapper(i), IntWrapper(-i));
        ++i;
    }
    writer->addAlreadySorted(IntWrapper(i), IntWrapper(-i));
    writer->done();

    EXPECT_EQ(sortCounters.sortSpillsCounter.get() - spillsBefore, 1);
}

class ContainerInMemIterTest : public ServiceContextMongoDTest {
    // TODO (SERVER-116165): Remove.
    unittest::ServerParameterGuard _ffContainerWrites{"featureFlagContainerWrites", true};
};

TEST_F(ContainerInMemIterTest, SpillDoesNotChangeResultAndUpdateStatistics) {
    static const int data[] = {6, 3, 7, 4, 0, 9, 5, 7, 1, 8};

    unittest::TempDir spillDir("InMemIterTests");
    SorterTracker sorterTracker;
    const SortOptions opts = SortOptions().Tracker(&sorterTracker);
    ContainerTraits<> containerTraits(makeOperationContext());
    auto spiller = containerTraits.makeSpiller(opts, spillDir.path());

    auto expectedIterator = makeInMemIterator(data, spiller);
    auto iteratorToSpill = makeInMemIterator(data, spiller);
    ASSERT_ITERATORS_EQUIVALENT_FOR_N_STEPS(expectedIterator, iteratorToSpill, 3);

    EXPECT_TRUE(iteratorToSpill->spillable());
    auto spilledIterator = iteratorToSpill->spill(opts, IWSorter::Settings{});
    EXPECT_FALSE(spilledIterator->spillable());
    ASSERT_ITERATORS_EQUIVALENT(expectedIterator, spilledIterator);

    EXPECT_EQ(sorterTracker.spilledRanges.loadRelaxed(), 1);
    EXPECT_EQ(sorterTracker.spilledKeyValuePairs.loadRelaxed(), 7);
}

// A test key that allocates its payload from the sorter's memory pool at construction, the same
// way key_string::PooledBuilder allocates key bytes in getKeys(), so pool-mode accounting runs
// with real fragments.
class PooledIntWrapper {
public:
    struct SorterDeserializeSettings {};  // unused

    PooledIntWrapper() = default;

    PooledIntWrapper(int32_t value, SharedBufferFragmentBuilder& pool) {
        PooledFragmentBuilder builder(pool);
        builder.appendNum(value);
        _fragment = builder.done();
    }

    int32_t value() const {
        BufReader reader(_fragment.get(), _fragment.size());
        return reader.read<LittleEndian<int32_t>>().value;
    }

    /// members for Sorter
    void serializeForSorter(BufBuilder& buf) const {
        buf.appendNum(value());
    }
    static PooledIntWrapper deserializeForSorter(BufReader& buf, const SorterDeserializeSettings&) {
        const int32_t value = buf.read<LittleEndian<int32_t>>().value;
        BufBuilder heapBuilder(sizeof(int32_t));
        heapBuilder.appendNum(value);
        const int size = heapBuilder.len();
        return PooledIntWrapper(SharedBufferFragment(heapBuilder.release(), size));
    }
    int memUsageForSorter() const {
        return static_cast<int>(_fragment.size());
    }
    // The payload is pool-owned, so it transfers with the fragment's refcount.
    PooledIntWrapper getOwned() const {
        return *this;
    }
    void makeOwned() {}

    std::string toString() const {
        return std::to_string(value());
    }

private:
    explicit PooledIntWrapper(SharedBufferFragment fragment) : _fragment(std::move(fragment)) {}

    SharedBufferFragment _fragment;
};

class PooledIntWrapperComparator {
public:
    PooledIntWrapperComparator(Direction dir = ASC) : _dir(dir) {}
    int operator()(const PooledIntWrapper& lhs, const PooledIntWrapper& rhs) const {
        if (lhs.value() == rhs.value())
            return 0;
        if (lhs.value() < rhs.value())
            return -1 * _dir;
        return 1 * _dir;
    }

private:
    Direction _dir;
};

using PIWIterator = Iterator<PooledIntWrapper, IntWrapper>;
using PIWSorter = Sorter<PooledIntWrapper, IntWrapper>;

class IncrementalSpillingSorterTest : public ServiceContextMongoDTest {
    // TODO (SERVER-116165): Remove.
    unittest::ServerParameterGuard _ffContainerWrites{"featureFlagContainerWrites", true};

protected:
    static constexpr size_t kBudgetBytes = 64 * 1024;
    // A single add may push the sorter past the budget by one element's worth of accounting.
    static constexpr size_t kMemAllowanceBytes = sizeof(PooledIntWrapper) + sizeof(IntWrapper);
    static constexpr int kNumKeys = 20000;

    // A bijection on [0, modulus) so that keys arrive unsorted but stay unique.
    static int scrambledKey(int i, int modulus) {
        return (i * 7919) % modulus;
    }

    // A sorter whose keys take their payload bytes from its memory pool, so the pool's fragments
    // are part of its memory accounting.
    struct PooledIncrementalSorter {
        std::unique_ptr<ContainerTraits<PooledIntWrapper, IntWrapper, PooledIntWrapperComparator>>
            traits;
        std::unique_ptr<PIWSorter> sorter;
    };

    PooledIncrementalSorter makePooledIncrementalSorter(const boost::filesystem::path& spillDir) {
        SortOptions opts =
            SortOptions{}.MaxMemoryUsageBytes(kBudgetBytes).UseMemoryPool(/*usePool=*/true);
        auto traits = std::make_unique<
            ContainerTraits<PooledIntWrapper, IntWrapper, PooledIntWrapperComparator>>(
            makeOperationContext());
        auto spiller = traits->makeSpiller(opts, spillDir);
        auto sorter =
            PIWSorter::make(opts, PooledIntWrapperComparator(ASC), std::move(spiller), {});
        return {std::move(traits), std::move(sorter)};
    }

    void expectSortedOutput(const std::unique_ptr<PIWIterator>& it, int expectedCount) {
        int previous = std::numeric_limits<int>::min();
        int count = 0;
        while (it->more()) {
            const auto [key, value] = it->next();
            EXPECT_GT(key.value(), previous);
            EXPECT_EQ(static_cast<int>(value), -key.value());
            previous = key.value();
            ++count;
        }
        EXPECT_EQ(count, expectedCount);
    }
};

// While spilling still bursts whole buffers, the filling buffer keeps its pool across spills. The
// keys take their payload bytes from that pool, so the sorter's accounting covers the pool's
// fragments.
TEST_F(IncrementalSpillingSorterTest, BurstSpillsStayWithinBudgetWithPools) {
    auto spillDir = makeSpillDir();
    auto incremental = makePooledIncrementalSorter(spillDir.path());

    auto* poolBefore = &incremental.sorter->memPool();
    size_t maxPoolUsage = 0;
    for (int i = 0; i < kNumKeys; ++i) {
        const int key = scrambledKey(i, kNumKeys);
        // Keys take their bytes from the pool before add(), as getKeys() does for index builds.
        PooledIntWrapper pooledKey(key, incremental.sorter->memPool());
        maxPoolUsage = std::max(maxPoolUsage, incremental.sorter->memPool().memUsage());
        incremental.sorter->add(pooledKey, -key);
        EXPECT_LE(incremental.sorter->stats().memUsage(), kBudgetBytes + kMemAllowanceBytes);
        // The reported usage must include the pool's bytes, not just the in-memory pairs.
        EXPECT_GE(incremental.sorter->stats().memUsage(), incremental.sorter->memPool().memUsage());
        if (i == kNumKeys / 2) {
            EXPECT_GT(incremental.sorter->memPool().memUsage(), 0);
        }
    }

    EXPECT_GT(incremental.sorter->stats().spilledRanges(), 1);
    EXPECT_EQ(&incremental.sorter->memPool(), poolBefore);
    // Each spill frees the blocks that held the spilled keys, so the pool reclaims memory.
    EXPECT_LT(incremental.sorter->memPool().memUsage(), maxPoolUsage);

    expectSortedOutput(incremental.sorter->done(), kNumKeys);
    EXPECT_GT(incremental.sorter->stats().bytesSorted(), 0);
}

using SorterBatchGuardTest = unittest::Test;

// A budget this small is entirely consumed by the memory the sorter reserves for its spill
// iterators, which leaves an effective budget of zero. So, every insertion outside of a batch
// spills.
constexpr size_t kSpillEveryInsertionBudgetBytes = 20;

// Roomy enough that the iterator reserve still leaves several KB, so a small batch stays in memory.
constexpr size_t kRoomyBudgetBytes = 64 * 1024;

std::unique_ptr<IWSorter> makeSorterWithBudget(const SortOptions& opts,
                                               const boost::filesystem::path& spillDir) {
    return IWSorter::make(opts, IWComparator(ASC), FileTraits<>::makeSpiller(opts, spillDir), {});
}

TEST_F(SorterBatchGuardTest, SpillsPerInsertionOutsideOfBatch) {
    auto spillDir = makeSpillDir();
    auto opts = SortOptions{}.MaxMemoryUsageBytes(kSpillEveryInsertionBudgetBytes);
    auto sorter = makeSorterWithBudget(opts, spillDir.path());

    for (int i = 0; i < 12; ++i) {
        sorter->add(i, -i);
    }

    // Without a batch the sorter spills as soon as an insertion crosses the budget, so against this
    // budget the insertions spill repeatedly. The exact range count is left unasserted because the
    // sorter also merges spilled ranges as its iterators accumulate.
    EXPECT_GT(sorter->stats().spilledRanges(), 1);
}

TEST_F(SorterBatchGuardTest, PicksUpRaisedMaxMemoryUsageBytesAfterSpillBoundary) {
    auto spillDir = makeSpillDir();
    size_t budgetBytes = kSpillEveryInsertionBudgetBytes;
    auto opts = SortOptions{}.MaxMemoryUsageBytesSource([&budgetBytes] { return budgetBytes; });
    auto sorter = makeSorterWithBudget(opts, spillDir.path());

    for (int i = 0; i < 12; ++i) {
        sorter->add(i, -i);
    }
    EXPECT_GT(sorter->stats().spilledRanges(), 1);
    auto spilledRangesBefore = sorter->stats().spilledRanges();

    budgetBytes = kRoomyBudgetBytes;
    for (int i = 12; i < 100; ++i) {
        sorter->add(i, -i);
    }

    // The raised budget is picked up at the next spill boundary, which is the spill triggered by
    // the first insertion after the raise, while the sorter still holds the old budget. Past that
    // boundary the accumulated data stays in memory instead of spilling per insertion.
    EXPECT_EQ(sorter->stats().spilledRanges(), spilledRangesBefore + 1);
}

TEST_F(SorterBatchGuardTest, PicksUpRaisedMaxMemoryUsageBytesAfterSpillBoundaryWithLimitedSorter) {
    auto spillDir = makeSpillDir();
    size_t budgetBytes = kSpillEveryInsertionBudgetBytes;
    auto opts =
        SortOptions{}.Limit(100).MaxMemoryUsageBytesSource([&budgetBytes] { return budgetBytes; });
    auto sorter = makeSorterWithBudget(opts, spillDir.path());

    for (int i = 0; i < 12; ++i) {
        sorter->add(i, -i);
    }
    EXPECT_GT(sorter->stats().spilledRanges(), 1);
    auto spilledRangesBefore = sorter->stats().spilledRanges();

    budgetBytes = kRoomyBudgetBytes;
    for (int i = 12; i < 100; ++i) {
        sorter->add(i, -i);
    }

    // The limited sorter picks up the raised budget at the next spill boundary just like the
    // unlimited one: one straddling spill, then the accumulated data stays in memory.
    EXPECT_EQ(sorter->stats().spilledRanges(), spilledRangesBefore + 1);
}

TEST_F(SorterBatchGuardTest, PicksUpLoweredMaxMemoryUsageBytesAfterSpillBoundary) {
    auto spillDir = makeSpillDir();
    size_t budgetBytes = kRoomyBudgetBytes;
    auto opts = SortOptions{}.MaxMemoryUsageBytesSource([&budgetBytes] { return budgetBytes; });
    auto sorter = makeSorterWithBudget(opts, spillDir.path());

    // Add until the roomy budget spills once.
    int i = 0;
    while (sorter->stats().spilledRanges() == 0) {
        sorter->add(i, -i);
        ++i;
        ASSERT_LT(i, 100000);
    }

    // Lower the budget, then add until the sorter spills again. That spill still runs under the
    // roomy budget the sorter holds, but it is the boundary at which the lowered budget is
    // picked up.
    budgetBytes = kSpillEveryInsertionBudgetBytes;
    while (sorter->stats().spilledRanges() == 1) {
        sorter->add(i, -i);
        ++i;
        ASSERT_LT(i, 100000);
    }

    // From that spill boundary on, every insertion spills again under the lowered budget, where
    // under the roomy budget they would have accumulated in memory.
    for (int numMore = 0; numMore < 12; ++numMore, ++i) {
        sorter->add(i, -i);
    }
    EXPECT_GE(sorter->stats().spilledRanges(), 14);
}

TEST_F(SorterBatchGuardTest, LoweredBudgetMergesSpilledRangesBelowNewIteratorCap) {
    auto spillDir = makeSpillDir();
    size_t budgetBytes = kRoomyBudgetBytes;
    auto opts = SortOptions{}.MaxMemoryUsageBytesSource([&budgetBytes] { return budgetBytes; });
    // Keep a handle on the spiller to observe the live number of spilled ranges.
    auto spiller = FileTraits<>::makeSpiller(opts, spillDir.path());
    auto* spillerRaw = spiller.get();
    auto sorter = IWSorter::make(opts, IWComparator(ASC), std::move(spiller), {});

    // Spill several times under the roomy budget. Its iterator reservation allows many more
    // ranges than this, so no merge runs yet and the ranges coexist.
    int i = 0;
    while (spillerRaw->iterators().size() < 4) {
        sorter->add(i, -i);
        ++i;
        ASSERT_LT(i, 1000000);
    }

    // Lower the budget to one that reserves room for a single iterator, then add until the
    // sorter spills again. That spill still runs under the roomy budget the sorter holds, but it
    // is the boundary at which the lowered budget is picked up.
    budgetBytes = kSpillEveryInsertionBudgetBytes;
    auto spilledRangesBefore = sorter->stats().spilledRanges();
    while (sorter->stats().spilledRanges() == spilledRangesBefore) {
        sorter->add(i, -i);
        ++i;
        ASSERT_LT(i, 1000000);
    }

    // That spill boundary both picked up the lowered budget and merged the pre-existing ranges
    // down to the single iterator the lowered budget reserves room for. Without the merge target
    // being clamped to the new iterator cap, half of the ranges would have been left open.
    EXPECT_EQ(spillerRaw->iterators().size(), 1);
}

TEST_F(SorterBatchGuardTest, ResumedSorterReadsAndKeepsRefreshingBudgetSource) {
    auto spillDir = makeSpillDir();
    size_t budgetBytes = kSpillEveryInsertionBudgetBytes;
    auto opts = SortOptions{}.MaxMemoryUsageBytesSource([&budgetBytes] { return budgetBytes; });

    IWSorter::PersistedState state;
    {
        auto sorterBeforeShutdown = IWSorter::make(
            opts, IWComparator(ASC), FileTraits<>::makeSpiller(opts, spillDir.path()), {});
        for (int i = 0; i < 12; ++i) {
            sorterBeforeShutdown->add(i, -i);
        }
        EXPECT_GT(sorterBeforeShutdown->stats().spilledRanges(), 1);
        state = sorterBeforeShutdown->persistDataForShutdown();
    }

    // Resume with the source now returning the roomy budget, as happens when a build resumes
    // after the limit was raised.
    budgetBytes = kRoomyBudgetBytes;
    auto optsResume =
        SortOptions{}.MaxMemoryUsageBytesSource([&budgetBytes] { return budgetBytes; });
    auto sorter = IWSorter::template makeFromExistingRanges<IWComparator>(
        state.storageIdentifier,
        state.ranges,
        optsResume,
        IWComparator(ASC),
        FileTraits<>::makeSpillerForResume(
            optsResume, spillDir.path(), sorter::kLatestChecksumVersion, state.storageIdentifier),
        /*settings=*/{});

    // The persisted ranges are accounted for, and the resumed sorter starts with the budget the
    // source returns now, not the one the ranges were persisted under: adding more data than the
    // tiny budget allows does not spill, because it fits in the roomy one.
    auto spilledRangesBefore = sorter->stats().spilledRanges();
    EXPECT_EQ(spilledRangesBefore, state.ranges.size());
    int i = 12;
    for (; i < 1000; ++i) {
        sorter->add(i, -i);
    }
    EXPECT_EQ(sorter->stats().spilledRanges(), spilledRangesBefore);

    // The resumed sorter keeps refreshing at spill boundaries: lower the source and add until the
    // next spill, which still runs under the roomy budget the sorter holds.
    budgetBytes = kSpillEveryInsertionBudgetBytes;
    while (sorter->stats().spilledRanges() == spilledRangesBefore) {
        sorter->add(i, -i);
        ++i;
        ASSERT_LT(i, 1000000);
    }

    // From that spill boundary on, every insertion spills again under the lowered budget.
    for (int numMore = 0; numMore < 12; ++numMore, ++i) {
        sorter->add(i, -i);
    }
    EXPECT_GE(sorter->stats().spilledRanges(), spilledRangesBefore + 13);
}

TEST_F(SorterBatchGuardTest, UnchangedLimitsLogNothingAtSpillBoundaries) {
    auto spillDir = makeSpillDir();
    size_t budgetBytes = kSpillEveryInsertionBudgetBytes;
    auto opts = SortOptions{}.MaxMemoryUsageBytesSource([&budgetBytes] { return budgetBytes; });
    auto sorter = makeSorterWithBudget(opts, spillDir.path());

    unittest::LogCaptureGuard logs;
    for (int i = 0; i < 12; ++i) {
        sorter->add(i, -i);
    }
    EXPECT_GT(sorter->stats().spilledRanges(), 1);

    // The source keeps returning the budget the sorter already holds, so no spill boundary logs
    // an update.
    EXPECT_EQ(logs.countBSONContainingSubset(BSON("id" << 13014900)), 0);

    // A change is logged exactly once, at the first spill boundary after it.
    budgetBytes = kRoomyBudgetBytes;
    sorter->add(100, -100);
    EXPECT_EQ(logs.countBSONContainingSubset(BSON("id" << 13014900)), 1);

    // Later spill boundaries stay quiet again: force two more spills under the now-roomy budget.
    auto spilledRangesBefore = sorter->stats().spilledRanges();
    int i = 101;
    while (sorter->stats().spilledRanges() < spilledRangesBefore + 2) {
        sorter->add(i, -i);
        ++i;
        ASSERT_LT(i, 1000000);
    }
    EXPECT_EQ(logs.countBSONContainingSubset(BSON("id" << 13014900)), 1);
}

TEST_F(SorterBatchGuardTest, RaisedBudgetLetsSpilledRangesAccumulateUpToNewIteratorCap) {
    auto spillDir = makeSpillDir();
    size_t budgetBytes = kSpillEveryInsertionBudgetBytes;
    auto opts = SortOptions{}.MaxMemoryUsageBytesSource([&budgetBytes] { return budgetBytes; });
    // Keep a handle on the spiller to observe the live number of spilled ranges.
    auto spiller = FileTraits<>::makeSpiller(opts, spillDir.path());
    auto* spillerRaw = spiller.get();
    auto sorter = IWSorter::make(opts, IWComparator(ASC), std::move(spiller), {});

    // Under the tiny budget the reservation fits a single iterator, so every spill merges the
    // open ranges back down to one.
    int i = 0;
    for (; i < 12; ++i) {
        sorter->add(i, -i);
    }
    EXPECT_EQ(spillerRaw->iterators().size(), 1);

    // Raise the budget. The next insertion still spills under the tiny budget the sorter holds,
    // and that spill boundary is where the raise is picked up. The two open ranges now exceed the
    // old single-iterator cap, but no merge runs because the raised cap leaves room.
    budgetBytes = kRoomyBudgetBytes;
    sorter->add(i, -i);
    ++i;
    EXPECT_EQ(spillerRaw->iterators().size(), 2);

    // One more spill under the roomy budget: ranges keep accumulating without merging.
    auto spilledRangesBefore = sorter->stats().spilledRanges();
    while (sorter->stats().spilledRanges() == spilledRangesBefore) {
        sorter->add(i, -i);
        ++i;
        ASSERT_LT(i, 1000000);
    }
    EXPECT_EQ(spillerRaw->iterators().size(), 3);
}

TEST_F(SorterBatchGuardTest, RefreshAppliesToTailSpilledAtFinalize) {
    auto spillDir = makeSpillDir();
    size_t budgetBytes = kRoomyBudgetBytes;
    auto opts = SortOptions{}.MaxMemoryUsageBytesSource([&budgetBytes] { return budgetBytes; });
    auto sorter = makeSorterWithBudget(opts, spillDir.path());

    // Spill once, then accumulate a tail that stays in memory under the roomy budget.
    int i = 0;
    while (sorter->stats().spilledRanges() == 0) {
        sorter->add(i, -i);
        ++i;
        ASSERT_LT(i, 1000000);
    }
    for (int n = 0; n < 100; ++n, ++i) {
        sorter->add(i, -i);
    }
    auto spilledRangesBefore = sorter->stats().spilledRanges();

    // The limit is lowered while the tail is in memory, so no insertion has spilled since the
    // change.
    budgetBytes = kSpillEveryInsertionBudgetBytes;

    // finalizeSpills() spills the in-memory tail, and that spill boundary is where the lowered
    // budget is picked up.
    unittest::LogCaptureGuard logs;
    sorter->finalizeSpills();
    EXPECT_GT(sorter->stats().spilledRanges(), spilledRangesBefore);
    EXPECT_EQ(logs.countBSONContainingSubset(BSON("id" << 13014900)), 1);
}

TEST_F(SorterBatchGuardTest, PicksUpLoweredIteratorsMemoryPercentageAfterSpillBoundary) {
    auto spillDir = makeSpillDir();
    size_t budgetBytes = kRoomyBudgetBytes;
    auto opts = SortOptions{}.MaxMemoryUsageBytesSource([&budgetBytes] { return budgetBytes; });
    // Keep a handle on the spiller to observe the live number of spilled ranges.
    auto spiller = FileTraits<>::makeSpiller(opts, spillDir.path());
    auto* spillerRaw = spiller.get();
    auto sorter = IWSorter::make(opts, IWComparator(ASC), std::move(spiller), {});

    // Spill several times under the default 10% iterator reservation, which leaves room for many
    // more ranges than this, so no merge runs yet.
    int i = 0;
    while (spillerRaw->iterators().size() < 4) {
        sorter->add(i, -i);
        ++i;
        ASSERT_LT(i, 1000000);
    }

    // Lower only the iterator percentage to one that reserves room for a single iterator. The
    // budget does not change.
    auto prevPercentage = maxIteratorsMemoryUsagePercentage.swap(0.0);
    ON_BLOCK_EXIT([prevPercentage] { maxIteratorsMemoryUsagePercentage.store(prevPercentage); });

    // Add until the sorter spills again under the roomy data budget it still holds. That spill
    // boundary is where the lowered percentage is picked up, and the pre-existing ranges are
    // merged down to the single iterator it reserves room for.
    auto spilledRangesBefore = sorter->stats().spilledRanges();
    while (sorter->stats().spilledRanges() == spilledRangesBefore) {
        sorter->add(i, -i);
        ++i;
        ASSERT_LT(i, 1000000);
    }
    EXPECT_EQ(spillerRaw->iterators().size(), 1);
}

TEST_F(SorterBatchGuardTest, BatchDefersSpillUntilFinish) {
    auto spillDir = makeSpillDir();
    auto opts = SortOptions{}.MaxMemoryUsageBytes(kSpillEveryInsertionBudgetBytes);
    auto sorter = makeSorterWithBudget(opts, spillDir.path());

    SorterBatchGuard batchGuard{*sorter};
    for (int i = 0; i < 12; ++i) {
        sorter->add(i, -i);
    }

    // The batch took the sorter well past its budget, but spilling stays suppressed so that the
    // batch is not split across a spill boundary. Exceeding the budget for the length of one batch
    // is the deliberate cost of keeping batches whole.
    EXPECT_EQ(sorter->stats().spilledRanges(), 0);
    EXPECT_GT(sorter->stats().memUsage(), kSpillEveryInsertionBudgetBytes);

    // Closing the batch spills everything accumulated during it, as a single range.
    batchGuard.finish();
    EXPECT_EQ(sorter->stats().spilledRanges(), 1);
}

TEST_F(SorterBatchGuardTest, BatchDefersSpillUntilFinishWithLimitedSorter) {
    auto spillDir = makeSpillDir();
    auto opts = SortOptions{}.Limit(100).MaxMemoryUsageBytes(kSpillEveryInsertionBudgetBytes);
    auto sorter = makeSorterWithBudget(opts, spillDir.path());

    SorterBatchGuard batchGuard{*sorter};
    for (int i = 0; i < 12; ++i) {
        sorter->add(i, -i);
    }
    EXPECT_EQ(sorter->stats().spilledRanges(), 0);

    batchGuard.finish();
    EXPECT_EQ(sorter->stats().spilledRanges(), 1);
}

TEST_F(SorterBatchGuardTest, DestructorWithoutFinishDoesNotSpill) {
    auto spillDir = makeSpillDir();
    auto opts = SortOptions{}.MaxMemoryUsageBytes(kSpillEveryInsertionBudgetBytes);
    auto sorter = makeSorterWithBudget(opts, spillDir.path());

    {
        SorterBatchGuard batchGuard{*sorter};
        for (int i = 0; i < 12; ++i) {
            sorter->add(i, -i);
        }
    }
    EXPECT_EQ(sorter->stats().spilledRanges(), 0);

    // The sorter is left over budget; the next insertion outside a batch spills it.
    sorter->add(100, -100);
    EXPECT_EQ(sorter->stats().spilledRanges(), 1);
}

TEST_F(SorterBatchGuardTest, FinishDoesNotSpillBatchThatStayedWithinBudget) {
    auto spillDir = makeSpillDir();
    auto opts = SortOptions{}.MaxMemoryUsageBytes(kRoomyBudgetBytes);
    auto sorter = makeSorterWithBudget(opts, spillDir.path());

    SorterBatchGuard batchGuard{*sorter};
    sorter->add(1, -1);
    batchGuard.finish();

    // Closing a batch only spills if the sorter is actually over its budget; a small batch stays in
    // memory exactly as it would without a guard.
    EXPECT_EQ(sorter->stats().spilledRanges(), 0);
}

TEST_F(SorterBatchGuardTest, DeferredSpillPreservesSortedOutput) {
    auto spillDir = makeSpillDir();
    auto opts = SortOptions{}.MaxMemoryUsageBytes(kSpillEveryInsertionBudgetBytes);
    auto sorter = makeSorterWithBudget(opts, spillDir.path());

    // Insert descending so that the output ordering comes from the sorter rather than the insertion
    // order, with the batch boundary falling in the middle of the data.
    {
        SorterBatchGuard batchGuard{*sorter};
        for (int i = 11; i >= 0; --i) {
            sorter->add(i, -i);
        }
        batchGuard.finish();
    }
    for (int i = 15; i >= 12; --i) {
        sorter->add(i, -i);
    }

    // Deferring a spill to the end of a batch must not lose or reorder anything: the merge of the
    // batch's range with the keys added afterwards still yields every pair in sorted order.
    auto expected = std::make_unique<IntIterator>(0, 16);
    auto actual = sorter->done();
    ASSERT_ITERATORS_EQUIVALENT(expected, actual);
}

using SorterBatchGuardDeathTest = SorterBatchGuardTest;

DEATH_TEST_F(SorterBatchGuardDeathTest, OnlyOneBatchAtATime, "!_spillingSuppressed") {
    auto spillDir = makeSpillDir();
    auto opts = SortOptions{}.MaxMemoryUsageBytes(kSpillEveryInsertionBudgetBytes);
    auto sorter = makeSorterWithBudget(opts, spillDir.path());

    SorterBatchGuard batchGuard{*sorter};
    SorterBatchGuard nestedBatchGuard{*sorter};
}

/**
 * This suite includes test cases for resumable index builds where the Sorter is reconstructed from
 * state persisted to disk during a previous clean shutdown.
 */
class MakeFromExistingRangesFixture : public ServiceContextMongoDTest {
public:
    static std::vector<SorterRange> makeSampleRanges();
    static std::unique_ptr<FileBasedSpiller<IntWrapper, IntWrapper, IWComparator>> makeSpiller(
        const SortOptions& opts,
        const boost::filesystem::path& path,
        SorterFileStats* fileStats,
        SorterChecksumVersion = sorter::kLatestChecksumVersion,
        std::string storageIdentifier = "");
};

// static
std::vector<SorterRange> MakeFromExistingRangesFixture::makeSampleRanges() {
    std::vector<SorterRange> ranges;
    // Sample data extracted from resumable_index_build_bulk_load_phase.js test run.
    ranges.push_back({0, 24, 18294710});
    return ranges;
}

// static
std::unique_ptr<FileBasedSpiller<IntWrapper, IntWrapper, IWComparator>>
MakeFromExistingRangesFixture::makeSpiller(const SortOptions& opts,
                                           const boost::filesystem::path& spillDir,
                                           SorterFileStats* fileStats,
                                           const SorterChecksumVersion checksumVersion,
                                           std::string storageIdentifier) {
    return makeFileSpiller(
        opts, spillDir, fileStats, checksumVersion, std::move(storageIdentifier));
}

template <typename Traits>
class MakeFromExistingRangesTypedTestBase : public MakeFromExistingRangesFixture {
public:
    static_assert(test::StorageTraits<Traits>);
    static constexpr bool kHasFileStats = Traits::kHasFileStats;

protected:
    void SetUp() override {
        MakeFromExistingRangesFixture::SetUp();
        if constexpr (std::is_constructible_v<Traits, ServiceContext::UniqueOperationContext>) {
            _storage.emplace(this->makeOperationContext());
        } else {
            _storage.emplace();
        }
    }

    Traits& storage() {
        return *_storage;
    }

private:
    boost::optional<Traits> _storage;
};

template <typename Traits>
class FileBasedMakeFromExistingRangesTest : public MakeFromExistingRangesTypedTestBase<Traits> {};

template <typename Traits>
class MakeFromExistingRangesTest : public MakeFromExistingRangesTypedTestBase<Traits> {
public:
    // TODO (SERVER-116165): Remove.
    unittest::ServerParameterGuard ffContainerWrites{"featureFlagContainerWrites", true};
};

using MakeFromExistingRangesTypes = ::testing::Types<FileTraits<>, ContainerTraits<>>;
TYPED_TEST_SUITE(MakeFromExistingRangesTest, MakeFromExistingRangesTypes);

using SorterMakeFromExistingRangesFileBasedTypes = ::testing::Types<FileTraits<>>;
TYPED_TEST_SUITE(FileBasedMakeFromExistingRangesTest, SorterMakeFromExistingRangesFileBasedTypes);

// Note that these tests use a spiller but do not exercise any of its behavior.
namespace {
using MakeFromExistingRangesDeathTest = MakeFromExistingRangesFixture;
DEATH_TEST_F(
    MakeFromExistingRangesDeathTest,
    NonZeroLimit,
    "Creating a Sorter from existing ranges is only available with the NoLimitSorter (limit 0)") {
    unittest::TempDir spillDir = makeSpillDir();
    auto opts = SortOptions().Limit(1ULL);
    IWSorter::template makeFromExistingRanges<IWComparator>(
        "",
        {},
        opts,
        IWComparator(ASC),
        makeSpiller(opts, spillDir.path(), /*fileStats=*/nullptr),
        /*settings=*/{});
}

DEATH_TEST_F(MakeFromExistingRangesDeathTest,
             EmptyStorageIdentifier,
             "!storageIdentifier.empty()") {
    unittest::TempDir spillDir = makeSpillDir();
    std::string storageIdentifier;
    auto opts = SortOptions();
    IWSorter::template makeFromExistingRanges<IWComparator>(
        storageIdentifier,
        {},
        opts,
        IWComparator(ASC),
        makeSpiller(opts,
                    spillDir.path(),
                    /*fileStats=*/nullptr,
                    sorter::kLatestChecksumVersion,
                    storageIdentifier),
        /*settings=*/{});
}

DEATH_TEST_F(MakeFromExistingRangesDeathTest, NullSpiller, "this->_spiller != nullptr") {
    unittest::TempDir spillDir = makeSpillDir();
    SorterTracker sorterTracker;

    auto opts =
        SortOptions().Limit(0).MaxMemoryUsageBytes(sizeof(IWSorter::Data)).Tracker(&sorterTracker);

    IWPair pairInsertedBeforeShutdown(1, 100);

    // This test uses two sorters. The first sorter is used to persist data to disk in a shutdown
    // scenario. On startup, we will fail to restore the original state due to having a nullptr
    // Spiller.
    IWSorter::PersistedState state;
    {
        auto sorterBeforeShutdown = IWSorter::template make<IWComparator>(
            opts,
            IWComparator(ASC),
            makeSpiller(opts, spillDir.path(), /*fileStats=*/nullptr),
            /*settings=*/{});
        sorterBeforeShutdown->add(pairInsertedBeforeShutdown.first,
                                  pairInsertedBeforeShutdown.second);
        state = sorterBeforeShutdown->persistDataForShutdown();
        EXPECT_FALSE(state.storageIdentifier.empty());
        EXPECT_EQ(1U, state.ranges.size()) << state.ranges.size();
        EXPECT_EQ(1, sorterBeforeShutdown->stats().numSorted());
    }

    // On restart, reconstruct sorter from persisted state.
    // We should fail because we are using a nullptr as the Spiller.
    IWSorter::template makeFromExistingRanges<IWComparator>(
        state.storageIdentifier,
        state.ranges,
        opts,
        IWComparator(ASC),
        std::shared_ptr<FileBasedSpiller<IntWrapper, IntWrapper, IWComparator>>(nullptr),
        /*settings=*/{});
}
}  // namespace

TYPED_TEST(FileBasedMakeFromExistingRangesTest, MissingFileOnResume) {
    auto storageIdentifier = "unused_sorter_storage";
    unittest::TempDir spillDir = makeSpillDir();
    SorterTracker sorterTracker;
    auto opts = SortOptions().Tracker(&sorterTracker);
    ASSERT_THROWS(
        IWSorter::template makeFromExistingRanges<IWComparator>(
            storageIdentifier,
            {},
            opts,
            IWComparator(ASC),
            this->storage().makeSpillerForResume(
                opts, spillDir.path(), sorter::kLatestChecksumVersion, storageIdentifier, {}),
            /*settings=*/{}),
        std::exception);
}

TYPED_TEST(FileBasedMakeFromExistingRangesTest, MissingStorage) {
    auto storageIdentifier = "unused_sorter_storage";
    auto spillDir = "unused_storage_location";
    SorterTracker sorterTracker;
    auto opts = SortOptions().Tracker(&sorterTracker);
    auto ranges = MakeFromExistingRangesFixture::makeSampleRanges();
    ASSERT_THROWS_WITH_CHECK(
        IWSorter::template makeFromExistingRanges<IWComparator>(
            storageIdentifier,
            ranges,
            opts,
            IWComparator(ASC),
            this->storage().makeSpillerForResume(
                opts, spillDir, sorter::kLatestChecksumVersion, storageIdentifier, ranges),
            /*settings=*/{}),
        std::exception,
        [&](const auto& ex) {
            ASSERT_STRING_CONTAINS(ex.what(), spillDir);
            ASSERT_STRING_CONTAINS(ex.what(), storageIdentifier);
        });
}

TYPED_TEST(FileBasedMakeFromExistingRangesTest, EmptyStorage) {
    unittest::TempDir spillDir = makeSpillDir();
    auto storageIdentifier = this->storage().makeEmptyStorage(spillDir.path());
    SorterTracker sorterTracker;
    auto opts = SortOptions().Tracker(&sorterTracker);
    auto ranges = MakeFromExistingRangesFixture::makeSampleRanges();
    // Throws unexpected empty storage.
    ASSERT_THROWS_CODE(
        IWSorter::template makeFromExistingRanges<IWComparator>(
            storageIdentifier,
            ranges,
            opts,
            IWComparator(ASC),
            this->storage().makeSpillerForResume(
                opts, spillDir.path(), sorter::kLatestChecksumVersion, storageIdentifier, ranges),
            /*settings=*/{}),
        DBException,
        16815);
}

TYPED_TEST(FileBasedMakeFromExistingRangesTest, CorruptedStorage) {
    unittest::TempDir spillDir = makeSpillDir();
    SorterTracker sorterTracker;
    auto opts = SortOptions().Tracker(&sorterTracker);
    auto storageIdentifier = this->storage().makeCorruptedStorage(spillDir.path());
    auto ranges = MakeFromExistingRangesFixture::makeSampleRanges();
    auto sorter = IWSorter::template makeFromExistingRanges<IWComparator>(
        storageIdentifier,
        ranges,
        opts,
        IWComparator(ASC),
        this->storage().makeSpillerForResume(
            opts, spillDir.path(), sorter::kLatestChecksumVersion, storageIdentifier, ranges),
        /*settings=*/{});

    // The number of spills is set when NoLimitSorter is constructed from existing ranges.
    EXPECT_EQ(ranges.size(), sorter->stats().spilledRanges());
    EXPECT_EQ(0, sorter->stats().numSorted());

    // Error reading storage.
    ASSERT_THROWS_CODE(sorter->done(), DBException, TypeParam::kCorruptedStorageErrorCode);
}

TYPED_TEST(MakeFromExistingRangesTest, RoundTrip) {
    unittest::TempDir spillDir = makeSpillDir();
    SorterTracker sorterTracker;

    auto opts =
        SortOptions()
            .Tracker(&sorterTracker)
            .MaxMemoryUsageBytes(sizeof(IWSorter::Data) + this->storage().iteratorSizeBytes());

    IWPair pairInsertedBeforeShutdown(1, 100);

    // This test uses two sorters. The first sorter is used to persist data to disk in a shutdown
    // scenario. On startup, we will restore the original state of the sorter using the persisted
    // data.
    IWSorter::PersistedState state;
    {
        auto sorterBeforeShutdown =
            IWSorter::make(opts,
                           IWComparator(ASC),
                           this->storage().makeSpiller(opts, spillDir.path()),
                           /*settings=*/{});
        sorterBeforeShutdown->add(pairInsertedBeforeShutdown.first,
                                  pairInsertedBeforeShutdown.second);
        state = sorterBeforeShutdown->persistDataForShutdown();
        EXPECT_FALSE(state.storageIdentifier.empty());
        EXPECT_EQ(1U, state.ranges.size()) << state.ranges.size();
        EXPECT_EQ(1, sorterBeforeShutdown->stats().numSorted());
    }

    // On restart, reconstruct sorter from persisted state.
    auto sorter = IWSorter::template makeFromExistingRanges<IWComparator>(
        state.storageIdentifier,
        state.ranges,
        opts,
        IWComparator(ASC),
        this->storage().makeSpillerForResume(opts,
                                             spillDir.path(),
                                             sorter::kLatestChecksumVersion,
                                             state.storageIdentifier,
                                             state.ranges),
        /*settings=*/{});

    // The number of spills is set when NoLimitSorter is constructed from existing ranges.
    EXPECT_EQ(state.ranges.size(), sorter->stats().spilledRanges());

    // Ensure that the restored sorter can accept additional data.
    IWPair pairInsertedAfterStartup(2, 200);
    sorter->add(pairInsertedAfterStartup.first, pairInsertedAfterStartup.second);

    // Technically this sorter has not sorted anything.
    EXPECT_EQ(0, sorter->stats().numSorted());

    // Read data from sorter.
    {
        auto iter = sorter->done();

        ASSERT(iter->more());
        auto pair1 = iter->next();
        EXPECT_EQ(pairInsertedBeforeShutdown.first, pair1.first)
            << pair1.first << "/" << pair1.second;
        EXPECT_EQ(pairInsertedBeforeShutdown.second, pair1.second)
            << pair1.first << "/" << pair1.second;

        ASSERT(iter->more());
        auto pair2 = iter->next();
        EXPECT_EQ(pairInsertedAfterStartup.first, pair2.first)
            << pair2.first << "/" << pair2.second;
        EXPECT_EQ(pairInsertedAfterStartup.second, pair2.second)
            << pair2.first << "/" << pair2.second;

        EXPECT_FALSE(iter->more());
    }
}

TYPED_TEST(MakeFromExistingRangesTest, GetPersistedState) {
    auto spillDir = makeSpillDir();
    auto opts = SortOptions{};
    auto sorter = IWSorter::make(
        opts, IWComparator(ASC), this->storage().makeSpiller(opts, spillDir.path()), {});

    IWPair data{1, 100};
    sorter->add(data.first, data.second);

    // Before spilling, Sorter::getPersistedState returns no sorted ranges.
    auto state = sorter->getPersistedState();
    EXPECT_FALSE(state.storageIdentifier.empty());
    EXPECT_EQ(state.ranges.size(), 0);

    // Sorter::persistDataForShutdown forces a spill and returns the sorted range.
    state = sorter->persistDataForShutdown();
    EXPECT_FALSE(state.storageIdentifier.empty());
    EXPECT_EQ(state.ranges.size(), 1);

    // After spilling, Sorter::getPersistedState returns the same as Sorter::persistDataForShutdown.
    state = sorter->getPersistedState();
    EXPECT_FALSE(state.storageIdentifier.empty());
    EXPECT_EQ(state.ranges.size(), 1);
}

TYPED_TEST(MakeFromExistingRangesTest, NextWithDeferredValues) {
    unittest::TempDir spillDir = makeSpillDir();
    auto opts = SortOptions().Tracker(nullptr);

    IWPair pair1(1, 100);
    IWPair pair2(2, 200);

    std::unique_ptr<SortedStorageWriter<IntWrapper, IntWrapper>> writer =
        this->storage().makeWriter(opts, spillDir.path());
    writer->addAlreadySorted(pair1.first, pair1.second);
    writer->addAlreadySorted(pair2.first, pair2.second);
    auto iter = writer->done();

    ASSERT(iter->more());
    IntWrapper key1 = iter->nextWithDeferredValue();
    IntWrapper value1 = iter->getDeferredValue();
    EXPECT_EQ(pair1.first, key1);
    EXPECT_EQ(pair1.second, value1);

    ASSERT(iter->more());
    IntWrapper key2 = iter->nextWithDeferredValue();
    IntWrapper value2 = iter->getDeferredValue();
    EXPECT_EQ(pair2.first, key2);
    EXPECT_EQ(pair2.second, value2);

    EXPECT_FALSE(iter->more());
}

TYPED_TEST(MakeFromExistingRangesTest, MergeSpillsTracksMergedSpillBatches) {
    unittest::TempDir spillDir = makeSpillDir();
    auto opts = SortOptions();

    auto spiller = this->storage().makeSpiller(opts, spillDir.path());

    constexpr size_t kInitialRanges = 7;
    constexpr size_t kNumTargetedSpills = 2;
    constexpr size_t kMaxSpillsPerMerge = 3;
    // [1, 2, 3, 4, 5, 6, 7] initial
    // [123, 456, 7]         3 merges
    // [1234567]             1 merge
    constexpr size_t kExpectedMergedSpills = 4;

    for (size_t i = 0; i < kInitialRanges; ++i) {
        std::vector<IWPair> oneRecord{{static_cast<int>(i), -static_cast<int>(i)}};
        spiller->spill(opts, IWSorter::Settings{}, oneRecord);
    }

    SorterTracker tracker;
    SorterStats sorterStats{&tracker};
    spiller->mergeSpills(opts,
                         IWSorter::Settings{},
                         sorterStats,
                         IWComparator(ASC),
                         kNumTargetedSpills,
                         kMaxSpillsPerMerge);

    EXPECT_LE(spiller->iterators().size(), kNumTargetedSpills);
    EXPECT_EQ(sorterStats.mergedSpills(), kExpectedMergedSpills);
    EXPECT_EQ(tracker.mergedSpills.loadRelaxed(), kExpectedMergedSpills);
}

template <typename Traits>
class SorterFinalizeSpillsTest : public MakeFromExistingRangesTypedTestBase<Traits> {
public:
    // TODO (SERVER-116165): Remove.
    unittest::ServerParameterGuard ffContainerWrites{"featureFlagContainerWrites", true};
};

TYPED_TEST_SUITE(SorterFinalizeSpillsTest, MakeFromExistingRangesTypes);

enum class SpillMode { kNone, kForced, kEveryAdd };

constexpr int kFinalizeSpillsNumPairs = 5;

/**
 * With maxIteratorsMemoryUsagePercentage at 1.0, returns sort options under which every add()
 * spills its own range and none of those spills merges ranges: all of the memory budget goes to
 * iterators, with room for one more iterator than there are pairs.
 */
SortOptions makeSpillEveryAddOptions(size_t iteratorSizeBytes) {
    return SortOptions().MaxMemoryUsageBytes((kFinalizeSpillsNumPairs + 1) * iteratorSizeBytes);
}

std::vector<std::string> getRanges(Spiller<IntWrapper, IntWrapper, IWComparator>& spiller) {
    std::vector<std::string> ranges;
    for (auto&& it : spiller.iterators()) {
        ranges.push_back(it->getRange().toBSON().toString());
    }
    return ranges;
}

/**
 * Adds pairs in descending order to a sorter with the given 'limit', spilling according to
 * 'spillMode', then reads them back with done(), calling finalizeSpills() first if 'finalizeFirst'
 * is true.
 */
template <typename Traits>
std::vector<IWPair> sortPairs(Traits& storage,
                              const boost::filesystem::path& spillDir,
                              unsigned long long limit,
                              SpillMode spillMode,
                              bool finalizeFirst) {
    auto opts = spillMode == SpillMode::kEveryAdd
        ? makeSpillEveryAddOptions(storage.iteratorSizeBytes())
        : SortOptions();
    opts.Limit(limit);
    auto sorter = IWSorter::make(opts, IWComparator(ASC), storage.makeSpiller(opts, spillDir), {});
    for (int i = kFinalizeSpillsNumPairs; i > 0; --i) {
        sorter->add(i, -i);
    }
    if (spillMode == SpillMode::kForced) {
        sorter->spill();
    }
    if (finalizeFirst) {
        sorter->finalizeSpills();
    }

    std::vector<IWPair> output;
    auto it = sorter->done();
    while (it->more()) {
        output.push_back(it->next());
    }
    return output;
}

TYPED_TEST(SorterFinalizeSpillsTest, DoneAfterFinalizeSpillsMatchesDone) {
    unittest::ServerParameterGuard iteratorsMemory{"maxIteratorsMemoryUsagePercentage", 1.0};
    auto spillDir = makeSpillDir();

    // LimitOneSorter never spills, so it is only checked without spilling.
    for (unsigned long long limit : {0ULL, 1ULL, 2ULL}) {
        for (auto spillMode : {SpillMode::kNone, SpillMode::kForced, SpillMode::kEveryAdd}) {
            if (limit == 1 && spillMode != SpillMode::kNone) {
                continue;
            }
            SCOPED_TRACE(fmt::format("limit: {}, spillMode: {}", limit, int(spillMode)));
            auto expected = sortPairs(this->storage(), spillDir.path(), limit, spillMode, false);
            auto actual = sortPairs(this->storage(), spillDir.path(), limit, spillMode, true);
            ASSERT_EQ(expected.size(), limit ? limit : kFinalizeSpillsNumPairs);
            ASSERT_EQ(actual.size(), expected.size());
            for (size_t i = 0; i < expected.size(); ++i) {
                EXPECT_EQ(actual[i].first, expected[i].first);
                EXPECT_EQ(actual[i].second, expected[i].second);
            }
        }
    }
}

TYPED_TEST(SorterFinalizeSpillsTest, FinalizeSpillsMergesSoDoneDoesNot) {
    unittest::ServerParameterGuard iteratorsMemory{"maxIteratorsMemoryUsagePercentage", 1.0};
    auto spillDir = makeSpillDir();

    for (unsigned long long limit : {0ULL, 2ULL}) {
        SCOPED_TRACE(fmt::format("limit: {}", limit));
        auto opts = makeSpillEveryAddOptions(this->storage().iteratorSizeBytes()).Limit(limit);
        auto spiller = this->storage().makeSpiller(opts, spillDir.path());
        auto sorter = IWSorter::make(opts, IWComparator(ASC), spiller, {});
        for (int i = kFinalizeSpillsNumPairs; i > 0; --i) {
            sorter->add(i, -i);
        }
        ASSERT_EQ(spiller->iterators().size(), static_cast<size_t>(kFinalizeSpillsNumPairs));
        ASSERT_EQ(sorter->stats().mergedSpills(), 0);

        // No memory is left for buffering ranges, so the final merge goes down to two ranges.
        sorter->finalizeSpills();
        EXPECT_EQ(spiller->iterators().size(), 2);
        const auto mergedSpills = sorter->stats().mergedSpills();
        EXPECT_GT(mergedSpills, 0U);
        const auto ranges = getRanges(*spiller);

        auto it = sorter->done();
        EXPECT_EQ(sorter->stats().mergedSpills(), mergedSpills);
        EXPECT_EQ(getRanges(*spiller), ranges);
        const int numExpected = limit ? limit : kFinalizeSpillsNumPairs;
        for (int i = 1; i <= numExpected; ++i) {
            ASSERT(it->more());
            auto [key, value] = it->next();
            EXPECT_EQ(key, IntWrapper(i));
            EXPECT_EQ(value, IntWrapper(-i));
        }
        EXPECT_FALSE(it->more());
    }
}

TYPED_TEST(SorterFinalizeSpillsTest, FinalizeSpillsKeepsUnspilledDataInMemory) {
    auto spillDir = makeSpillDir();
    auto opts = SortOptions();
    auto spiller = this->storage().makeSpiller(opts, spillDir.path());
    auto sorter = IWSorter::make(opts, IWComparator(ASC), spiller, {});
    for (int i = kFinalizeSpillsNumPairs; i > 0; --i) {
        sorter->add(i, -i);
    }

    sorter->finalizeSpills();
    EXPECT_TRUE(spiller->iterators().empty());
    EXPECT_EQ(sorter->stats().spilledRanges(), 0);

    auto it = sorter->done();
    EXPECT_TRUE(spiller->iterators().empty());
    EXPECT_EQ(sorter->stats().spilledRanges(), 0);
    for (int i = 1; i <= kFinalizeSpillsNumPairs; ++i) {
        ASSERT(it->more());
        EXPECT_EQ(it->next().first, IntWrapper(i));
    }
    EXPECT_FALSE(it->more());
}

TYPED_TEST(SorterFinalizeSpillsTest, FinalizeSpillsAfterForcedSpillKeepsOneRange) {
    auto spillDir = makeSpillDir();
    auto opts = SortOptions();
    auto spiller = this->storage().makeSpiller(opts, spillDir.path());
    auto sorter = IWSorter::make(opts, IWComparator(ASC), spiller, {});
    for (int i = kFinalizeSpillsNumPairs; i > 0; --i) {
        sorter->add(i, -i);
    }
    sorter->spill();
    ASSERT_EQ(spiller->iterators().size(), 1);

    sorter->finalizeSpills();
    EXPECT_EQ(spiller->iterators().size(), 1);
    EXPECT_EQ(sorter->stats().spilledRanges(), 1);
    EXPECT_EQ(sorter->stats().mergedSpills(), 0);

    auto it = sorter->done();
    EXPECT_EQ(spiller->iterators().size(), 1);
    EXPECT_EQ(sorter->stats().spilledRanges(), 1);
    for (int i = 1; i <= kFinalizeSpillsNumPairs; ++i) {
        ASSERT(it->more());
        EXPECT_EQ(it->next().first, IntWrapper(i));
    }
    EXPECT_FALSE(it->more());
}

TYPED_TEST(SorterFinalizeSpillsTest, FinalizeSpillsPersistsInMemoryRemainder) {
    auto spillDir = makeSpillDir();
    auto opts = SortOptions();
    auto sorter = IWSorter::make(
        opts, IWComparator(ASC), this->storage().makeSpiller(opts, spillDir.path()), {});
    for (int i = kFinalizeSpillsNumPairs; i > 2; --i) {
        sorter->add(i, -i);
    }
    sorter->spill();
    for (int i = 2; i > 0; --i) {
        sorter->add(i, -i);
    }

    sorter->finalizeSpills();
    auto state = sorter->getPersistedState();

    auto expectAllPairs = [](IWSorter::Iterator& it) {
        for (int i = 1; i <= kFinalizeSpillsNumPairs; ++i) {
            ASSERT(it.more());
            auto [key, value] = it.next();
            EXPECT_EQ(key, IntWrapper(i));
            EXPECT_EQ(value, IntWrapper(-i));
        }
        EXPECT_FALSE(it.more());
    };
    expectAllPairs(*sorter->done());
    // The spill file is only guaranteed to be flushed once the sorter is destroyed.
    sorter.reset();

    auto resumed = IWSorter::template makeFromExistingRanges<IWComparator>(
        state.storageIdentifier,
        state.ranges,
        opts,
        IWComparator(ASC),
        this->storage().makeSpillerForResume(opts,
                                             spillDir.path(),
                                             sorter::kLatestChecksumVersion,
                                             state.storageIdentifier,
                                             state.ranges),
        /*settings=*/{});
    expectAllPairs(*resumed->done());
}

TYPED_TEST(SorterFinalizeSpillsTest, DoneAfterFailedFinalizeSpillsReturnsAllPairs) {
    auto spillDir = makeSpillDir();
    auto opts = SortOptions();
    auto sorter = IWSorter::make(
        opts, IWComparator(ASC), this->storage().makeSpiller(opts, spillDir.path()), {});
    for (int i = kFinalizeSpillsNumPairs; i > 2; --i) {
        sorter->add(i, -i);
    }
    sorter->spill();
    for (int i = 2; i > 0; --i) {
        sorter->add(i, -i);
    }

    {
        FailPointEnableBlock fp("simulateAvailableDiskSpace", BSON("bytes" << 0LL));
        ASSERT_THROWS_CODE(sorter->finalizeSpills(), DBException, ErrorCodes::OutOfDiskSpace);
    }

    auto it = sorter->done();
    for (int i = 1; i <= kFinalizeSpillsNumPairs; ++i) {
        ASSERT(it->more());
        auto [key, value] = it->next();
        EXPECT_EQ(key, IntWrapper(i));
        EXPECT_EQ(value, IntWrapper(-i));
    }
    EXPECT_FALSE(it->more());
}

TYPED_TEST(MakeFromExistingRangesTest, MergeSpillsRejectsDisjointRanges) {
    unittest::TempDir spillDir = makeSpillDir();
    auto opts = SortOptions();

    auto spiller = this->storage().makeSpiller(opts, spillDir.path());
    auto spillSingleKey = [&](int key) {
        std::vector<IWPair> oneRecord{{key, -key}};
        spiller->spill(opts, IWSorter::Settings{}, oneRecord);
    };

    spillSingleKey(50);   // [0, 1)
    spillSingleKey(75);   // [1, 2)
    spillSingleKey(100);  // [2, 3)

    // Reorder to create a gap: [0, 1), [2, 3), [1, 2).
    std::swap(spiller->iterators()[1], spiller->iterators()[2]);
    SorterStats sorterStats{nullptr};

    ASSERT_THROWS_CODE(
        spiller->mergeSpills(opts, IWSorter::Settings{}, sorterStats, IWComparator(ASC), 2, 2),
        DBException,
        12017001);
}

TYPED_TEST(MakeFromExistingRangesTest, MergeSpillsRejectsDecreasingOffsets) {
    unittest::TempDir spillDir = makeSpillDir();
    auto opts = SortOptions();

    auto spiller = this->storage().makeSpiller(opts, spillDir.path());
    using IteratorPtr = std::shared_ptr<sorter::Iterator<IntWrapper, IntWrapper>>;
    auto makeRange = [](int64_t start, int64_t end) -> IteratorPtr {
        return std::make_shared<RangeOnlyIterator>(SorterRange{start, end, 0});
    };

    spiller->iterators().push_back(makeRange(0, 1));
    spiller->iterators().push_back(makeRange(2, 1));  // end < start
    SorterStats sorterStats{nullptr};

    ASSERT_THROWS_CODE(
        spiller->mergeSpills(opts, IWSorter::Settings{}, sorterStats, IWComparator(ASC), 1, 2),
        DBException,
        12017000);
}

TYPED_TEST(FileBasedMakeFromExistingRangesTest, ChecksumVersion) {
    unittest::TempDir spillDir = makeSpillDir();
    auto opts = SortOptions().Tracker(nullptr);

    // By default checksum version should be v2
    {
        auto sorter = IWSorter::make(opts,
                                     IWComparator(ASC),
                                     this->storage().makeSpiller(opts, spillDir.path()),
                                     /*settings=*/{});
        sorter->add(1, -1);
        auto state = sorter->persistDataForShutdown();
        EXPECT_EQ(state.ranges[0].getChecksumVersion(), sorter::kLatestChecksumVersion);
        EXPECT_EQ(state.ranges[0].getChecksum(), 1921809301);
    }

    // Setting checksum version to v1 results in using v1 but getChecksumVersion() returning none
    // because v1 did not persist a version.
    {
        auto sorter = IWSorter::make(
            opts,
            IWComparator(ASC),
            this->storage().makeSpiller(opts, spillDir.path(), SorterChecksumVersion::v1),
            /*settings=*/{});
        sorter->add(1, -1);
        auto state = sorter->persistDataForShutdown();
        EXPECT_EQ(state.ranges[0].getChecksumVersion(), boost::none);
        EXPECT_EQ(state.ranges[0].getChecksum(), 4121002018);
    }
}

TYPED_TEST(MakeFromExistingRangesTest, ValidChecksumValidation) {
    unittest::TempDir spillDir = makeSpillDir();
    auto state = this->storage().makeSpillState(spillDir.path());
    auto it = IWSorter::template makeFromExistingRanges<IWComparator>(
                  state.storageIdentifier,
                  state.ranges,
                  state.opts,
                  state.comp,
                  this->storage().makeSpillerForResume(state.opts,
                                                       spillDir.path(),
                                                       sorter::kLatestChecksumVersion,
                                                       state.storageIdentifier,
                                                       state.ranges),
                  /*settings=*/{})
                  ->done();
    ASSERT_ITERATORS_EQUIVALENT(it, std::make_unique<IntIterator>(0, 10));
}

TYPED_TEST(FileBasedMakeFromExistingRangesTest, IncompleteReadDoesNotReportChecksumError) {
    unittest::TempDir spillDir = makeSpillDir();
    auto state = this->storage().makeSpillState(spillDir.path());
    this->storage().corruptSpillState(state);
    auto it = IWSorter::template makeFromExistingRanges<IWComparator>(
                  state.storageIdentifier,
                  state.ranges,
                  state.opts,
                  state.comp,
                  this->storage().makeSpillerForResume(state.opts,
                                                       spillDir.path(),
                                                       sorter::kLatestChecksumVersion,
                                                       state.storageIdentifier,
                                                       state.ranges),
                  /*settings=*/{})
                  ->done();
    // Read the first (and only) block of data, but don't deserialize any of it
    ASSERT(it->more());
    // it's destructor doesn't check the checksum since we didn't use everything
}

namespace {
using FileBasedMakeFromExistingRangesDeathTest = MakeFromExistingRangesFixture;

class ContainerBasedMakeFromExistingRangesDeathTest : public MakeFromExistingRangesFixture {
    unittest::ServerParameterGuard _ffContainerWrites{"featureFlagContainerWrites", true};

protected:
    void SetUp() override {
        MakeFromExistingRangesFixture::SetUp();
        _traits.emplace(makeOperationContext());
    }

    ContainerTraits<>& storage() {
        return *_traits;
    }

private:
    boost::optional<ContainerTraits<>> _traits;
};

DEATH_TEST_F(ContainerBasedMakeFromExistingRangesDeathTest,
             CompleteReadReportsChecksumError,
             "Possible corruption of data.") {
    unittest::TempDir spillDir = makeSpillDir();
    auto state = storage().makeSpillState(spillDir.path());
    storage().corruptSpillState(state);
    auto it = IWSorter::template makeFromExistingRanges<IWComparator>(
                  state.storageIdentifier,
                  state.ranges,
                  state.opts,
                  state.comp,
                  storage().makeSpillerForResume(state.opts,
                                                 spillDir.path(),
                                                 sorter::kLatestChecksumVersion,
                                                 state.storageIdentifier,
                                                 state.ranges),
                  /*settings=*/{})
                  ->done();
    ASSERT_ITERATORS_EQUIVALENT(it, std::make_unique<IntIterator>(0, 10));
}

DEATH_TEST_F(FileBasedMakeFromExistingRangesDeathTest,
             CompleteReadReportsChecksumError,
             "Data read from disk does not match what was written to disk.") {
    unittest::TempDir spillDir = makeSpillDir();
    auto state = FileTraits<>::makeSpillState(spillDir.path());
    FileTraits<>::corruptSpillState(state);
    auto it = IWSorter::template makeFromExistingRanges<IWComparator>(
                  state.storageIdentifier,
                  state.ranges,
                  state.opts,
                  state.comp,
                  FileTraits<>::makeSpillerForResume(state.opts,
                                                     spillDir.path(),
                                                     sorter::kLatestChecksumVersion,
                                                     state.storageIdentifier,
                                                     state.ranges),
                  /*settings=*/{})
                  ->done();
    ASSERT_ITERATORS_EQUIVALENT(it, std::make_unique<IntIterator>(0, 10));
    // it's destructor ends up checking the checksum and aborts due to it being wrong
}

DEATH_TEST_F(FileBasedMakeFromExistingRangesDeathTest,
             CompleteReadReportsChecksumErrorFromIncorrectChecksumVersion,
             "Data read from disk does not match what was written to disk.") {
    unittest::TempDir spillDir = makeSpillDir();
    auto state = FileTraits<>::makeSpillState(spillDir.path());
    state.ranges[0].setChecksumVersion(boost::none);
    auto it = IWSorter::template makeFromExistingRanges<IWComparator>(
                  state.storageIdentifier,
                  state.ranges,
                  state.opts,
                  state.comp,
                  makeSpiller(state.opts,
                              spillDir.path(),
                              /*fileStats=*/nullptr,
                              sorter::kLatestChecksumVersion,
                              state.storageIdentifier),
                  /*settings=*/{})
                  ->done();
    ASSERT_ITERATORS_EQUIVALENT(it, std::make_unique<IntIterator>(0, 10));
    // it's destructor ends up checking the checksum and aborts due to it being wrong (because we
    // used the wrong checksum algorithm)
}
}  // namespace

using Key = IntWrapper;
struct Doc {
    Key time;

    bool operator==(const Doc& other) const {
        return time == other.time;
    }

    void serializeForSorter(BufBuilder& buf) const {
        time.serializeForSorter(buf);
    }

    struct SorterDeserializeSettings {};
    static Doc deserializeForSorter(BufReader& buf, const SorterDeserializeSettings&) {
        return {IntWrapper::deserializeForSorter(buf, {})};
    }

    int memUsageForSorter() const {
        return sizeof(Doc);
    }

    Doc getOwned() const {
        return *this;
    }

    void makeOwned() {}
};
struct ComparatorAsc {
    int operator()(Key x, Key y) const {
        return x - y;
    }
};
struct ComparatorDesc {
    int operator()(Key x, Key y) const {
        return y - x;
    }
};
struct BoundMakerAsc {
    Key operator()(Key k, const Doc&) const {
        return k - 10;
    }
    Document serialize(const query_shape::SerializationOptions& opts = {}) const {
        MONGO_UNREACHABLE;
    }
};
struct BoundMakerDesc {
    Key operator()(Key k, const Doc&) const {
        return k + 10;
    }
    Document serialize(const query_shape::SerializationOptions& opts = {}) const {
        MONGO_UNREACHABLE;
    }
};
struct NoBoundAsc {
    Key operator()(Key k, const Doc&) const {
        return -1'000'000'000;
    }
    Document serialize(const query_shape::SerializationOptions& opts = {}) const {
        MONGO_UNREACHABLE;
    }
};

using S = BoundedSorterInterface<Key, Doc>;
using SAsc = BoundedSorter<Key, Doc, ComparatorAsc, BoundMakerAsc>;
using SAscNoBound = BoundedSorter<Key, Doc, ComparatorAsc, NoBoundAsc>;
using SDesc = BoundedSorter<Key, Doc, ComparatorDesc, BoundMakerDesc>;

class BoundedSorterTestBase : public ServiceContextMongoDTest {
protected:
    void SetUp() override {
        ServiceContextMongoDTest::SetUp();
        sorter = makeAsc({});
    }

public:
    std::vector<Doc> sort(std::vector<Doc> input, int expectedSize = -1) {
        std::vector<Doc> output;
        auto push = [&](Doc doc) {
            output.push_back(doc);
        };

        for (auto&& doc : input) {
            sorter->add(doc.time, doc);
            while (sorter->getState() == S::State::kReady)
                push(sorter->next().second);
        }
        sorter->done();

        while (sorter->getState() == S::State::kReady)
            push(sorter->next().second);
        ASSERT(sorter->getState() == S::State::kDone);

        ASSERT_EQ(output.size(), expectedSize == -1 ? input.size() : expectedSize);
        return output;
    }

    static void assertSorted(const std::vector<Doc>& docs, bool ascending = true) {
        for (size_t i = 1; i < docs.size(); ++i) {
            Doc prev = docs[i - 1];
            Doc curr = docs[i];
            if (ascending) {
                EXPECT_LE(prev.time, curr.time);
            } else {
                EXPECT_GE(prev.time, curr.time);
            }
        }
    }

    std::unique_ptr<S> makeAsc(
        SortOptions options,
        std::shared_ptr<sorter::Spiller<Key, Doc, ComparatorAsc>> spiller = nullptr,
        bool checkInput = true) {
        return std::make_unique<SAsc>(
            options, ComparatorAsc{}, BoundMakerAsc{}, spiller, checkInput);
    }
    std::unique_ptr<S> makeAscNoBound(
        SortOptions options,
        std::shared_ptr<sorter::Spiller<Key, Doc, ComparatorAsc>> spiller = nullptr,
        bool checkInput = true) {
        return std::make_unique<SAscNoBound>(
            options, ComparatorAsc{}, NoBoundAsc{}, spiller, checkInput);
    }
    std::unique_ptr<S> makeDesc(
        SortOptions options,
        std::shared_ptr<sorter::Spiller<Key, Doc, ComparatorDesc>> spiller = nullptr,
        bool checkInput = true) {
        return std::make_unique<SDesc>(
            options, ComparatorDesc{}, BoundMakerDesc{}, spiller, checkInput);
    }

    SorterTracker sorterTracker;
    std::unique_ptr<S> sorter;
};

template <typename Traits>
class BoundedSorterTest : public BoundedSorterTestBase {
public:
    Traits& storage() {
        return *_storage;
    }

protected:
    void SetUp() override {
        BoundedSorterTestBase::SetUp();
        if constexpr (std::is_constructible_v<Traits, ServiceContext::UniqueOperationContext>) {
            _storage.emplace(this->makeOperationContext());
        } else {
            _storage.emplace();
        }
    }

    void TearDown() override {
        sorter.reset();
        _storage.reset();
        BoundedSorterTestBase::TearDown();
    }

private:
    // TODO (SERVER-109578): Remove.
    unittest::ServerParameterGuard _ffContainerWrites{"featureFlagContainerWrites", true};
    boost::optional<Traits> _storage;
};

using BoundedSorterTraits =
    ::testing::Types<FileTraits<Key, Doc, ComparatorAsc>, ContainerTraits<Key, Doc, ComparatorAsc>>;
TYPED_TEST_SUITE(BoundedSorterTest, BoundedSorterTraits);

using FileBasedBoundedSorterTest = BoundedSorterTestBase;

TYPED_TEST(BoundedSorterTest, Empty) {
    ASSERT(this->sorter->getState() == S::State::kWait);

    this->sorter->done();
    ASSERT(this->sorter->getState() == S::State::kDone);
}
TYPED_TEST(BoundedSorterTest, Sorted) {
    auto output = this->sort({
        {0},
        {3},
        {10},
        {11},
        {12},
        {13},
        {14},
        {15},
        {16},
    });
    this->assertSorted(output);
}

TYPED_TEST(BoundedSorterTest, SortedExceptOne) {
    auto output = this->sort({
        {0},
        {3},
        {10},
        // Swap 11 and 12.
        {12},
        {11},
        {13},
        {14},
        {15},
        {16},
    });
    this->assertSorted(output);
}

TYPED_TEST(BoundedSorterTest, AlmostSorted) {
    auto output = this->sort({
        // 0 and 11 cannot swap.
        {0},
        {11},
        {13},
        {10},
        {12},
        // 3 and 14 cannot swap.
        {3},
        {14},
        {15},
        {16},
    });
    this->assertSorted(output);
}

TYPED_TEST(BoundedSorterTest, WrongInput) {
    std::vector<Doc> input = {
        {3},
        {4},
        {5},
        {10},
        {15},
        // This 1 is too far out of order: it's more than 10 away from 15.
        // So it will appear too late in the output.
        // We will still be hanging on to anything in the range [5, inf).
        // So we will have already returned 3, 4.
        {1},
        {16},
    };

    // Disable input order checking so we can see what happens.
    this->sorter = this->makeAsc({}, /*spiller=*/nullptr, /*checkInput=*/false);
    auto output = this->sort(input);
    ASSERT_EQ(output.size(), 7);

    EXPECT_EQ(output[0].time, 3);
    EXPECT_EQ(output[1].time, 4);
    EXPECT_EQ(output[2].time, 1);  // Out of order.
    EXPECT_EQ(output[3].time, 5);
    EXPECT_EQ(output[4].time, 10);
    EXPECT_EQ(output[5].time, 15);
    EXPECT_EQ(output[6].time, 16);

    // Test that by default, bad input like this would be detected.
    this->sorter = this->makeAsc({});
    ASSERT(this->sorter->checkInput());
    ASSERT_THROWS_CODE(this->sort(input), DBException, 6369910);
}

TYPED_TEST(BoundedSorterTest, MemoryLimitsNoExtSortAllowed) {
    auto options = SortOptions().MaxMemoryUsageBytes(16);
    this->sorter = this->makeAsc(options);

    std::vector<Doc> input = {
        {0},
        {3},
        {10},
        {11},
        {12},
        {13},
        {14},
        {15},
        {16},
    };

    ASSERT_THROWS_CODE(
        this->sort(input), DBException, ErrorCodes::QueryExceededMemoryLimitNoDiskUseAllowed);
}

TYPED_TEST(BoundedSorterTest, SpillSorted) {
    unittest::TempDir spillDir = makeSpillDir();
    auto options = SortOptions().MaxMemoryUsageBytes(16).Tracker(&this->sorterTracker);
    this->sorter = this->makeAsc(options, this->storage().makeSpiller(options, spillDir.path()));

    auto output = this->sort({
        {0},
        {3},
        {10},
        {11},
        {12},
        {13},
        {14},
        {15},
        {16},
    });
    this->assertSorted(output);

    EXPECT_EQ(this->sorter->stats().spilledRanges(), 3);
}

TYPED_TEST(BoundedSorterTest, SpillSortedExceptOne) {
    unittest::TempDir spillDir = makeSpillDir();
    auto options = SortOptions().MaxMemoryUsageBytes(16);
    this->sorter = this->makeAsc(options, this->storage().makeSpiller(options, spillDir.path()));

    auto output = this->sort({
        {0},
        {3},
        {10},
        // Swap 11 and 12.
        {12},
        {11},
        {13},
        {14},
        {15},
        {16},
    });
    this->assertSorted(output);

    EXPECT_EQ(this->sorter->stats().spilledRanges(), 3);
}

TYPED_TEST(BoundedSorterTest, SpillAlmostSorted) {
    unittest::TempDir spillDir = makeSpillDir();
    auto options = SortOptions().MaxMemoryUsageBytes(16).Tracker(&this->sorterTracker);
    this->sorter = this->makeAsc(options, this->storage().makeSpiller(options, spillDir.path()));

    auto output = this->sort({
        // 0 and 11 cannot swap.
        {0},
        {11},
        {13},
        {10},
        {12},
        // 3 and 14 cannot swap.
        {3},
        {14},
        {15},
        {16},
    });
    this->assertSorted(output);

    EXPECT_EQ(this->sorter->stats().spilledRanges(), 2);
}

TYPED_TEST(BoundedSorterTest, SpillWrongInput) {
    unittest::TempDir spillDir = makeSpillDir();
    auto options = SortOptions().MaxMemoryUsageBytes(16);

    std::vector<Doc> input = {
        {3},
        {4},
        {5},
        {10},
        {15},
        // This 1 is too far out of order: it's more than 10 away from 15.
        // So it will appear too late in the output.
        // We will still be hanging on to anything in the range [5, inf).
        // So we will have already returned 3, 4.
        {1},
        {16},
    };

    // Disable input order checking so we can see what happens.
    this->sorter = this->makeAsc(
        options, this->storage().makeSpiller(options, spillDir.path()), /*checkInput=*/false);
    auto output = this->sort(input);
    ASSERT_EQ(output.size(), 7);

    EXPECT_EQ(output[0].time, 3);
    EXPECT_EQ(output[1].time, 4);
    EXPECT_EQ(output[2].time, 1);  // Out of order.
    EXPECT_EQ(output[3].time, 5);
    EXPECT_EQ(output[4].time, 10);
    EXPECT_EQ(output[5].time, 15);
    EXPECT_EQ(output[6].time, 16);

    EXPECT_EQ(this->sorter->stats().spilledRanges(), 2);


    // Test that by default, bad input like this would be detected.
    this->sorter = this->makeAsc(options, this->storage().makeSpiller(options, spillDir.path()));
    ASSERT(this->sorter->checkInput());
    ASSERT_THROWS_CODE(this->sort(input), DBException, 6369910);
}

TYPED_TEST(BoundedSorterTest, LimitNoSpill) {
    unittest::TempDir spillDir = makeSpillDir();
    auto options = SortOptions().MaxMemoryUsageBytes(40).Tracker(&this->sorterTracker).Limit(2);
    this->sorter = this->makeAsc(options, this->storage().makeSpiller(options, spillDir.path()));

    auto output = this->sort(
        {
            // 0 and 11 cannot swap.
            {0},
            {11},
            {13},
            {10},
            {12},
            // 3 and 14 cannot swap.
            {3},
            {14},
            {15},
            {16},
        },
        2);
    this->assertSorted(output);
    // Also check that the correct values made it into the top K.
    EXPECT_EQ(output[0].time, 0);
    EXPECT_EQ(output[1].time, 3);

    EXPECT_EQ(this->sorter->stats().spilledRanges(), 0);
}

TYPED_TEST(BoundedSorterTest, LimitSpill) {
    unittest::TempDir spillDir = makeSpillDir();
    auto options = SortOptions().MaxMemoryUsageBytes(40).Tracker(&this->sorterTracker).Limit(3);
    this->sorter = this->makeAsc(options, this->storage().makeSpiller(options, spillDir.path()));

    auto output = this->sort(
        {
            // 0 and 11 cannot swap.
            {0},
            {11},
            {13},
            {10},
            {12},
            // 3 and 14 cannot swap.
            {3},
            {14},
            {15},
            {16},
        },
        3);
    this->assertSorted(output);
    // Also check that the correct values made it into the top K.
    EXPECT_EQ(output[0].time, 0);
    EXPECT_EQ(output[1].time, 3);
    EXPECT_EQ(output[2].time, 10);

    EXPECT_EQ(this->sorter->stats().spilledRanges(), 1);
}

TYPED_TEST(BoundedSorterTest, ForceSpill) {
    unittest::TempDir spillDir = makeSpillDir();
    auto options =
        SortOptions().MaxMemoryUsageBytes(100 * 1024 * 1024).Tracker(&this->sorterTracker);
    this->sorter = this->makeAsc(options, this->storage().makeSpiller(options, spillDir.path()));

    std::vector<Doc> input = {
        {7},
        {6},
        {-2},
        {-3},
        {9},  // will return -1
        {7},
        {6},
        {-1},
        {0},
        {11},  // will return 0
        {5},
        {4},
        {1},
        {12},  // will return 1
        {3},
        {2},
    };

    std::vector<Doc> output;
    for (size_t i = 0; i < input.size(); ++i) {
        this->sorter->add(input[i].time, std::move(input[i]));
        while (this->sorter->getState() == S::State::kReady) {
            output.push_back(this->sorter->next().second);
        }
        if (i % 3 == 2) {
            this->sorter->forceSpill();
        }
    }
    this->sorter->done();

    while (this->sorter->getState() == S::State::kReady) {
        output.push_back(this->sorter->next().second);
    }
    ASSERT(this->sorter->getState() == S::State::kDone);

    EXPECT_EQ(output.size(), input.size());
    this->assertSorted(output);

    EXPECT_EQ(this->sorter->stats().spilledRanges(), 5);
    EXPECT_EQ(this->sorter->stats().spilledKeyValuePairs(), 13);
}

TYPED_TEST(BoundedSorterTest, DescSorted) {
    this->sorter = this->makeDesc({});
    auto output = this->sort({
        {16},
        {15},
        {14},
        {13},
        {12},
        {11},
        {10},
        {3},
        {0},
    });
    this->assertSorted(output, /* ascending */ false);
}

TYPED_TEST(BoundedSorterTest, DescSortedExceptOne) {
    this->sorter = this->makeDesc({});

    auto output = this->sort({

        {16},
        {15},
        {14},
        {13},
        // Swap 11 and 12.
        {11},
        {12},
        {10},
        {3},
        {0},
    });
    this->assertSorted(output, /* ascending */ false);
}

TYPED_TEST(BoundedSorterTest, DescAlmostSorted) {
    this->sorter = this->makeDesc({});

    auto output = this->sort({
        {16},
        {15},
        // 3 and 14 cannot swap.
        {14},
        {3},
        {12},
        {10},
        {13},
        // 0 and 11 cannot swap.
        {11},
        {0},
    });
    this->assertSorted(output, /* ascending */ false);
}

TYPED_TEST(BoundedSorterTest, DescWrongInput) {
    std::vector<Doc> input = {
        {16},
        {14},
        {10},
        {5},
        {3},
        // This 15 is too far out of order: it's more than 10 away from 3.
        // So it will appear too late in the output.
        // We will still be hanging on to anything in the range [-inf, 13).
        // So we will have already returned 16, 14.
        {15},
        {1},
    };

    // Disable input order checking so we can see what happens.
    this->sorter = this->makeDesc({}, /*spiller=*/nullptr, /*checkInput=*/false);
    auto output = this->sort(input);
    ASSERT_EQ(output.size(), 7);

    EXPECT_EQ(output[0].time, 16);
    EXPECT_EQ(output[1].time, 14);
    EXPECT_EQ(output[2].time, 15);  // Out of order.
    EXPECT_EQ(output[3].time, 10);
    EXPECT_EQ(output[4].time, 5);
    EXPECT_EQ(output[5].time, 3);
    EXPECT_EQ(output[6].time, 1);

    // Test that by default, bad input like this would be detected.
    this->sorter = this->makeDesc({});
    ASSERT(this->sorter->checkInput());
    ASSERT_THROWS_CODE(this->sort(input), DBException, 6369910);
}

TYPED_TEST(BoundedSorterTest, CompoundAsc) {
    {
        auto output = this->sort({
            {1001},
            {1005},
            {1004},
            {1007},
        });
        this->assertSorted(output);
    }

    {
        // After restart(), the sorter accepts new input.
        // The new values are compared to each other, but not compared to any of the old values,
        // so it's fine for the new values to be smaller even though the sort is ascending.
        this->sorter->restart();
        auto output = this->sort({
            {1},
            {5},
            {4},
            {7},
        });
        this->assertSorted(output);
    }

    {
        // restart() can be called any number of times.
        this->sorter->restart();
        auto output = this->sort({
            {11},
            {15},
            {14},
            {17},
        });
        this->assertSorted(output);
    }
}

TYPED_TEST(BoundedSorterTest, CompoundDesc) {
    this->sorter = this->makeDesc({});
    {
        auto output = this->sort({
            {1007},
            {1004},
            {1005},
            {1001},
        });
        this->assertSorted(output, /* ascending */ false);
    }

    {
        // After restart(), the sorter accepts new input.
        // The new values are compared to each other, but not compared to any of the old values,
        // so it's fine for the new values to be smaller even though the sort is ascending.
        this->sorter->restart();
        auto output = this->sort({
            {7},
            {4},
            {5},
            {1},
        });
        this->assertSorted(output, /* ascending */ false);
    }

    {
        // restart() can be called any number of times.
        this->sorter->restart();
        auto output = this->sort({
            {17},
            {14},
            {15},
            {11},
        });
        this->assertSorted(output, /* ascending */ false);
    }
}

TYPED_TEST(BoundedSorterTest, CompoundLimit) {
    // A limit applies to the entire sorter, not to each partition of a compound sort.

    // Example where the limit lands in the first partition.
    this->sorter = this->makeAsc(SortOptions().Limit(2));
    {
        auto output = this->sort(
            {
                {1001},
                {1005},
                {1004},
                {1007},
            },
            2);
        this->assertSorted(output);
        // Also check that the correct values made it into the top K.
        EXPECT_EQ(output[0].time, 1001);
        EXPECT_EQ(output[1].time, 1004);

        this->sorter->restart();
        output = this->sort(
            {
                {1},
                {5},
                {4},
                {7},
            },
            0);

        this->sorter->restart();
        output = this->sort(
            {
                {11},
                {15},
                {14},
                {17},
            },
            0);
    }

    // Example where the limit lands in the second partition.
    this->sorter = this->makeAsc(SortOptions().Limit(6));
    {
        auto output = this->sort({
            {1001},
            {1005},
            {1004},
            {1007},
        });
        this->assertSorted(output);

        this->sorter->restart();
        output = this->sort(
            {
                {1},
                {5},
                {4},
                {7},
            },
            2);
        // Also check that the correct values made it into the top K.
        EXPECT_EQ(output[0].time, 1);
        EXPECT_EQ(output[1].time, 4);

        this->sorter->restart();
        output = this->sort(
            {
                {11},
                {15},
                {14},
                {17},
            },
            0);
    }
}

TYPED_TEST(BoundedSorterTest, CompoundSpill) {
    unittest::TempDir spillDir = makeSpillDir();
    auto options = SortOptions().Tracker(&this->sorterTracker).MaxMemoryUsageBytes(40);
    this->sorter = this->makeAsc(options, this->storage().makeSpiller(options, spillDir.path()));

    // When each partition is small enough, we don't spill.
    EXPECT_EQ(this->sorter->stats().spilledRanges(), 0);
    auto output = this->sort({
        {1001},
        {1007},
    });
    this->assertSorted(output);
    EXPECT_EQ(this->sorter->stats().spilledRanges(), 0);

    // If any individual partition is large enough, we do spill.
    this->sorter->restart();
    EXPECT_EQ(this->sorter->stats().spilledRanges(), 0);
    output = this->sort({
        {1},
        {5},
        {5},
        {5},
        {5},
        {5},
        {5},
        {5},
        {5},
        {4},
        {7},
    });
    this->assertSorted(output);
    EXPECT_EQ(this->sorter->stats().spilledRanges(), 1);

    // If later partitions are small again, they don't spill.
    this->sorter->restart();
    EXPECT_EQ(this->sorter->stats().spilledRanges(), 1);
    output = this->sort({
        {11},
        {17},
    });
    this->assertSorted(output);
    EXPECT_EQ(this->sorter->stats().spilledRanges(), 1);
}

TYPED_TEST(BoundedSorterTest, LargeSpill) {
    static const Key kKey = 1;
    static constexpr uint64_t kMemoryLimit = 4 * sorter::kSortedFileBufferSize;
    static const int kPerEntryMemUsage = kKey.memUsageForSorter() + Doc{kKey}.memUsageForSorter();
    static size_t kDocCountToCauseSpilling = (kMemoryLimit / kPerEntryMemUsage) + 1;

    unittest::TempDir spillDir = makeSpillDir();
    auto options = SortOptions().MaxMemoryUsageBytes(kMemoryLimit);
    this->sorter =
        this->makeAscNoBound(options, this->storage().makeSpiller(options, spillDir.path()));

    std::vector<Doc> input;
    input.reserve(kDocCountToCauseSpilling);
    for (size_t i = 0; i < kDocCountToCauseSpilling; ++i) {
        input.emplace_back(Doc{kKey});
    }

    this->assertSorted(this->sort(input));
    EXPECT_GE(this->sorter->stats().spilledRanges(), 1);
}
template <typename Traits>
class SpillerMergeDiskSpaceTest : public MakeFromExistingRangesTypedTestBase<Traits> {
    // TODO (SERVER-116165): Remove.
    unittest::ServerParameterGuard ffContainerWrites{"featureFlagContainerWrites", true};
};

TYPED_TEST_SUITE(SpillerMergeDiskSpaceTest, MakeFromExistingRangesTypes);

TYPED_TEST(SpillerMergeDiskSpaceTest, MergeSpillsRespectsDiskSpaceCheck) {
    using Traits = TypeParam;
    // Simulate available disk space strictly below the test threshold so that any
    // call to ensureSufficientDiskSpaceForSpilling() will fail with OutOfDiskSpace.
    FailPointEnableBlock fp(
        "simulateAvailableDiskSpace",
        BSON("bytes" << static_cast<long long>(testSpillingMinAvailableDiskSpaceBytes - 1)));

    unittest::TempDir spillDir = makeSpillDir();
    SortOptions opts;

    auto& storage = this->storage();
    auto spiller = storage.makeSpiller(opts, spillDir.path(), sorter::kLatestChecksumVersion);
    ASSERT(spiller);

    std::vector<IWPair> data{{1, 10}, {2, 20}, {3, 30}, {4, 40}};
    std::span<IWPair> span{data};

    spiller->spill(opts, IWSorter::Settings{}, span.subspan(0, 2));
    spiller->spill(opts, IWSorter::Settings{}, span.subspan(2, 2));

    SorterStats sorterStats{/*sorterTracker=*/nullptr};

    // mergeSpills() must call ensureSufficientDiskSpaceForSpilling(...) and propagate
    // OutOfDiskSpace when the simulated available space is below the threshold.
    ASSERT_THROWS_CODE(spiller->mergeSpills(opts,
                                            IWSorter::Settings{},
                                            sorterStats,
                                            IWComparator(ASC),
                                            /*numTargetedSpills=*/1,
                                            /*maxSpillsPerMerge=*/2),
                       DBException,
                       ErrorCodes::OutOfDiskSpace);
}
}  // namespace
}  // namespace sorter
}  // namespace mongo

template class ::mongo::Sorter<::mongo::sorter::Key, ::mongo::sorter::Doc>;
template class ::mongo::BoundedSorter<::mongo::sorter::Key,
                                      ::mongo::sorter::Doc,
                                      ::mongo::sorter::IWComparator,
                                      ::mongo::sorter::BoundMakerAsc>;
template class ::mongo::BoundedSorter<::mongo::sorter::Key,
                                      ::mongo::sorter::Doc,
                                      ::mongo::sorter::IWComparator,
                                      ::mongo::sorter::BoundMakerDesc>;
