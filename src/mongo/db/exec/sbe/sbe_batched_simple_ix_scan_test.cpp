// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/exec/sbe/expressions/expression.h"
#include "mongo/db/exec/sbe/sbe_plan_stage_test.h"
#include "mongo/db/exec/sbe/stages/batched_simple_ix_scan.h"
#include "mongo/db/exec/sbe/stages/plan_stats.h"
#include "mongo/db/exec/sbe/values/block_interface.h"
#include "mongo/db/exec/sbe/values/slot.h"
#include "mongo/db/exec/sbe/values/value.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/query/multiple_collection_accessor.h"
#include "mongo/db/query/plan_yield_policy.h"
#include "mongo/db/query/plan_yield_policy_sbe.h"
#include "mongo/db/record_id.h"
#include "mongo/db/repl/storage_interface.h"
#include "mongo/db/shard_role/shard_catalog/catalog_raii.h"
#include "mongo/db/shard_role/shard_catalog/collection.h"
#include "mongo/db/shard_role/shard_catalog/collection_options.h"
#include "mongo/db/shard_role/shard_catalog/index_catalog.h"
#include "mongo/db/shard_role/shard_catalog/index_catalog_entry.h"
#include "mongo/db/shard_role/transaction_resources.h"
#include "mongo/db/storage/key_string/key_string.h"
#include "mongo/db/storage/recovery_unit.h"
#include "mongo/db/storage/sorted_data_interface.h"
#include "mongo/db/storage/write_unit_of_work.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <vector>

namespace mongo::sbe {
namespace {

/**
 * Records the number of index keys that the 'stage' had examined at the time of each yield.
 */
class RecordYieldPositionsCallbacks final : public YieldPolicyCallbacks {
public:
    RecordYieldPositionsCallbacks(const PlanStage** stage, std::vector<size_t>* yieldPositions)
        : _stage(stage), _yieldPositions(yieldPositions) {}

    void duringYield(OperationContext*) const override {
        auto stats = static_cast<const IndexScanStats*>((*_stage)->getSpecificStats());
        _yieldPositions->push_back(stats->keysExamined);
    }

    void preCheckInterruptOnly(OperationContext*) const override {}

    // Not meaningfully cloneable: the callbacks point into the test's own state.
    std::unique_ptr<YieldPolicyCallbacks> clone() const override {
        return nullptr;
    }

private:
    const PlanStage** _stage;
    std::vector<size_t>* _yieldPositions;
};

class BatchedSimpleIndexScanStageTest : public PlanStageTestFixture {
public:
    // The test fixture creates an index with integer keys in the range [1, kNumKeys], where each
    // entry with key _i_ has a record id 10 * _i_.
    static constexpr int kNumKeys = 12;

    static int64_t ridForKey(int a) {
        return a * 10;
    }

    static std::vector<int64_t> ridsForKeys(int lowKey, int highKey) {
        std::vector<int64_t> rids;
        for (int a = lowKey; a <= highKey; ++a) {
            rids.push_back(ridForKey(a));
        }
        return rids;
    }

    using Batches = std::vector<std::vector<int64_t>>;

    // A batch of record ids along with the snapshot id that the stage reported for it.
    struct BatchWithSnapshot {
        std::vector<int64_t> rids;
        int64_t snapshotId;
    };

    const NamespaceString nss =
        NamespaceString::createNamespaceString_forTest("testdb.sbe_batched_simple_ix_scan_test");

    void setUp() override {
        PlanStageTestFixture::setUp();

        auto opCtx = operationContext();
        ASSERT_OK(storageInterface()->createCollection(opCtx, nss, CollectionOptions()));
        ASSERT_OK(storageInterface()->createIndexesOnEmptyCollection(
            opCtx, nss, {BSON("v" << 2 << "name" << "a_1" << "key" << BSON("a" << 1))}));

        AutoGetCollection autoColl(opCtx, nss, MODE_IX);
        auto entry = autoColl->getIndexCatalog()->findIndexByName(opCtx, "a_1");
        auto sdi = entry->accessMethod()->asSortedData()->getSortedDataInterface();
        auto& ru = *shard_role_details::getRecoveryUnit(opCtx);

        WriteUnitOfWork wuow(opCtx);
        for (int a = 1; a <= kNumKeys; ++a) {
            key_string::Builder key(sdi->getKeyStringVersion(), sdi->getOrdering());
            key.appendNumberInt(a);
            key.appendRecordId(RecordId{ridForKey(a)});
            ASSERT_OK(std::get<Status>(sdi->insert(opCtx, ru, key.getValueCopy(), false)));
        }
        wuow.commit();
    }

    void tearDown() override {
        _mca.reset();
        _coll.reset();
        PlanStageTestFixture::tearDown();
    }

    const CollectionAcquisition& acquireTestCollection() {
        auto opCtx = operationContext();
        _coll.emplace(acquireCollection(
            opCtx,
            CollectionAcquisitionRequest::fromOpCtx(opCtx, nss, AcquisitionPrerequisites::kRead),
            MODE_IS));
        _mca.emplace(*_coll);
        attachCollectionAcquisition(*_mca);
        return *_coll;
    }

    std::unique_ptr<EExpression> makeSeekKey(int a, key_string::Discriminator discriminator) {
        auto opCtx = operationContext();
        auto entry = _coll->getCollectionPtr()->getIndexCatalog()->findIndexByName(opCtx, "a_1");
        auto sdi = entry->accessMethod()->asSortedData()->getSortedDataInterface();
        key_string::Builder kb(sdi->getKeyStringVersion(), sdi->getOrdering(), discriminator);
        kb.appendNumberInt(a);
        kb.appendDiscriminator(discriminator);
        auto [tag, val] = value::makeKeyString(kb.getValueCopy());
        return makeE<EConstant>(tag, val);
    }

    std::unique_ptr<PlanStage> makeStage(size_t maxIndexKeyBatchCount,
                                         int lowKey,
                                         int highKey,
                                         value::SlotId ridSlot,
                                         boost::optional<value::SlotId> snapshotIdSlot,
                                         PlanYieldPolicySBE* yieldPolicy) {
        if (!_coll) {
            acquireTestCollection();
        }
        return makeS<BatchedSimpleIndexScanStage>(
            _coll->uuid(),
            nss.dbName(),
            "a_1",
            maxIndexKeyBatchCount,
            ridSlot,
            snapshotIdSlot,
            /*indexIdentSlot=*/boost::none,
            makeSeekKey(lowKey, key_string::Discriminator::kExclusiveBefore),
            makeSeekKey(highKey, key_string::Discriminator::kExclusiveAfter),
            yieldPolicy,
            kEmptyPlanNodeId);
    }

    static const value::Int64RecordIdBlock* getBlock(value::SlotAccessor* ridAccessor) {
        auto [tag, val] = ridAccessor->getViewOfValue();
        ASSERT_EQ(tag, value::TypeTags::valueBlock);
        auto* block = dynamic_cast<value::Int64RecordIdBlock*>(value::getValueBlock(val));
        ASSERT(block);
        return block;
    }

    static int64_t getSnapshotId(value::SlotAccessor* snapshotIdAccessor) {
        auto [tag, val] = snapshotIdAccessor->getViewOfValue();
        ASSERT_EQ(tag, value::TypeTags::NumberInt64);
        return value::bitcastTo<int64_t>(val);
    }

    /**
     * Scans the index from 'lowKey' to 'highKey' (both inclusive) with the given batch size and
     * checks that the record ids produced by the calls to getNext() match the 'expected' values,
     * one inner vector per call. The scan runs three times: on the freshly opened stage, again
     * after closing and reopening it, and again on a clone of it.
     */
    void assertScan(size_t maxIndexKeyBatchCount,
                    int lowKey,
                    int highKey,
                    const Batches& expected) {
        auto ctx = makeCompileCtx();
        auto ridSlot = generateSlotId();
        auto stage = makeStage(maxIndexKeyBatchCount,
                               lowKey,
                               highKey,
                               ridSlot,
                               /*snapshotIdSlot=*/boost::none,
                               getYieldPolicy());

        auto accessor = prepareTree(ctx.get(), stage.get(), ridSlot);

        auto runScan = [&](PlanStage* root, value::SlotAccessor* ridAccessor) {
            Batches batches;
            while (root->getNext() == PlanState::ADVANCED) {
                ASSERT_LT(batches.size(), static_cast<size_t>(kNumKeys));
                batches.push_back(getBlock(ridAccessor)->getVector());
            }
            return batches;
        };

        // First scan, on the freshly opened stage.
        ASSERT_EQ(runScan(stage.get(), accessor), expected);

        // Second scan, after closing and reopening the stage.
        stage->close();
        stage->open(false);
        ASSERT_EQ(runScan(stage.get(), accessor), expected);
        stage->close();

        // Third scan, on a clone of the stage.
        auto cloneCtx = makeCompileCtx();
        auto clone = stage->clone();
        auto cloneAccessor = prepareTree(cloneCtx.get(), clone.get(), ridSlot);
        ASSERT_EQ(runScan(clone.get(), cloneAccessor), expected);
        clone->close();
    }

    /**
     * Scans keys [1, kNumKeys] using a yield policy that yields on every 'yieldEvery'-th yield
     * check and verifies that:
     *  - yields do not change the batches: every batch except the last is full, exactly as in a
     *    scan with no yields;
     *  - each call to getNext() checks for a yield exactly once, after it reads its batch, so that
     *    yields only ever happen between batches;
     *  - when 'withSnapshotIdSlot' is true, each batch reports the snapshot that its keys were read
     *    from, so two batches report the same snapshot id if and only if no yield occurred between
     *    them.
     */
    void assertScanWithYields(size_t maxIndexKeyBatchCount,
                              int yieldEvery,
                              bool withSnapshotIdSlot) {
        // Make the yield policy consult its iteration counter on every check, so that yields happen
        // deterministically based on 'yieldEvery' rather than on elapsed time.
        unittest::ServerParameterGuard yieldIterations{"internalQueryExecYieldIterations",
                                                       yieldEvery};

        // The yield policy downgrades itself to INTERRUPT_ONLY if it is created while the
        // operation holds no locks, so acquire the collection first.
        acquireTestCollection();

        const PlanStage* stageForCallback = nullptr;
        std::vector<size_t> yieldPositions;
        auto yieldPolicy = PlanYieldPolicySBE::make(
            operationContext(),
            PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
            operationContext()->getServiceContext()->getFastClockSource(),
            yieldEvery,
            Milliseconds{Hours{1}},
            std::make_unique<RecordYieldPositionsCallbacks>(&stageForCallback, &yieldPositions));

        auto ctx = makeCompileCtx();
        auto ridSlot = generateSlotId();
        auto snapshotIdSlot = withSnapshotIdSlot ? boost::optional<value::SlotId>{generateSlotId()}
                                                 : boost::optional<value::SlotId>{};
        auto stage = makeStage(maxIndexKeyBatchCount,
                               /*lowKey=*/1,
                               /*highKey=*/kNumKeys,
                               ridSlot,
                               snapshotIdSlot,
                               yieldPolicy.get());
        stageForCallback = stage.get();

        prepareTree(ctx.get(), stage.get());
        yieldPolicy->registerPlan(stage.get());
        auto ridAccessor = stage->getAccessor(*ctx, ridSlot);
        auto snapshotIdAccessor =
            snapshotIdSlot ? stage->getAccessor(*ctx, *snapshotIdSlot) : nullptr;

        std::vector<BatchWithSnapshot> batches;
        while (stage->getNext() == PlanState::ADVANCED) {
            ASSERT_LT(batches.size(), static_cast<size_t>(kNumKeys));
            batches.push_back({getBlock(ridAccessor)->getVector(),
                               snapshotIdAccessor ? getSnapshotId(snapshotIdAccessor) : 0});
        }
        stage->close();

        ASSERT_FALSE(yieldPositions.empty()) << "Expected the scan to yield at least once";

        Batches expectedBatches;
        for (int lowKey = 1; lowKey <= kNumKeys;
             lowKey += static_cast<int>(maxIndexKeyBatchCount)) {
            auto highKey =
                std::min(lowKey + static_cast<int>(maxIndexKeyBatchCount) - 1, int{kNumKeys});
            expectedBatches.push_back(ridsForKeys(lowKey, highKey));
        }
        Batches actualBatches;
        for (auto&& batch : batches) {
            actualBatches.push_back(batch.rids);
        }
        ASSERT_EQ(actualBatches, expectedBatches);

        // The yield check in the Nth call to getNext() happens after the stage has read N batches
        // of keys. The final call, which returns IS_EOF, also checks for a yield.
        std::vector<size_t> expectedYieldPositions;
        const size_t numGetNextCalls = batches.size() + 1;
        for (size_t call = yieldEvery; call <= numGetNextCalls; call += yieldEvery) {
            expectedYieldPositions.push_back(
                std::min(call * maxIndexKeyBatchCount, static_cast<size_t>(kNumKeys)));
        }
        ASSERT_EQ(yieldPositions, expectedYieldPositions);

        if (withSnapshotIdSlot) {
            // Count how many yields preceded the reads of each batch's keys. Batches in the same
            // "epoch" must share a snapshot id, and batches in different epochs must not.
            size_t batchStart = 0;
            std::vector<size_t> epochs;
            for (auto&& batch : batches) {
                epochs.push_back(std::count_if(yieldPositions.begin(),
                                               yieldPositions.end(),
                                               [&](size_t p) { return p <= batchStart; }));
                batchStart += batch.rids.size();
            }
            for (size_t i = 1; i < batches.size(); ++i) {
                if (epochs[i] == epochs[i - 1]) {
                    ASSERT_EQ(batches[i].snapshotId, batches[i - 1].snapshotId) << "batch " << i;
                } else {
                    ASSERT_NE(batches[i].snapshotId, batches[i - 1].snapshotId) << "batch " << i;
                }
            }
        }
    }

private:
    boost::optional<CollectionAcquisition> _coll;
    boost::optional<MultipleCollectionAccessor> _mca;
};

using Batches = BatchedSimpleIndexScanStageTest::Batches;

TEST_F(BatchedSimpleIndexScanStageTest, BatchCountOneNoMatches) {
    assertScan(/*maxIndexKeyBatchCount=*/1, 100, 200, Batches{});
}

TEST_F(BatchedSimpleIndexScanStageTest, BatchCountOneMultipleMatches) {
    assertScan(/*maxIndexKeyBatchCount=*/1, 2, 5, (Batches{{20}, {30}, {40}, {50}}));
}

TEST_F(BatchedSimpleIndexScanStageTest, BatchCountFiveNoMatches) {
    assertScan(/*maxIndexKeyBatchCount=*/5, 100, 200, Batches{});
}

TEST_F(BatchedSimpleIndexScanStageTest, BatchCountFiveFewerMatchesThanBatchSize) {
    // Keys 2 through 4 are 3 keys: a single partial batch.
    assertScan(/*maxIndexKeyBatchCount=*/5, 2, 4, (Batches{{20, 30, 40}}));
}

TEST_F(BatchedSimpleIndexScanStageTest, BatchCountFiveMatchesEvenMultipleOfBatchSize) {
    // Keys 2 through 11 are 10 keys: exactly two full batches.
    assertScan(/*maxIndexKeyBatchCount=*/5,
               2,
               11,
               (Batches{{20, 30, 40, 50, 60}, {70, 80, 90, 100, 110}}));
}

TEST_F(BatchedSimpleIndexScanStageTest, BatchCountFiveShortFinalBatch) {
    // Keys 2 through 12 are 11 keys: two full batches and a partial batch of one.
    assertScan(/*maxIndexKeyBatchCount=*/5,
               2,
               12,
               (Batches{{20, 30, 40, 50, 60}, {70, 80, 90, 100, 110}, {120}}));
}

TEST_F(BatchedSimpleIndexScanStageTest, YieldsBetweenBatchesWithSnapshotIdSlot) {
    // Keys 1 through 12 in batches of 3 make four getNext() calls that return batches plus one
    // that returns IS_EOF. Yielding on every second call yields after the second and fourth
    // batches.
    assertScanWithYields(
        /*maxIndexKeyBatchCount=*/3, /*yieldEvery=*/2, /*withSnapshotIdSlot=*/true);
}

TEST_F(BatchedSimpleIndexScanStageTest, YieldsBetweenBatchesWithoutSnapshotIdSlot) {
    assertScanWithYields(
        /*maxIndexKeyBatchCount=*/3, /*yieldEvery=*/2, /*withSnapshotIdSlot=*/false);
}

TEST_F(BatchedSimpleIndexScanStageTest, YieldsAfterEveryBatch) {
    // Every batch, including the short final one, reports a different snapshot id.
    assertScanWithYields(
        /*maxIndexKeyBatchCount=*/5, /*yieldEvery=*/1, /*withSnapshotIdSlot=*/true);
}

TEST_F(BatchedSimpleIndexScanStageTest, YieldsOnlyOnFinalCall) {
    // Keys 1 through 12 in batches of 4 make three getNext() calls that return full batches. The
    // only yield happens in the fourth call, which returns IS_EOF, so all three batches report the
    // same snapshot id.
    assertScanWithYields(
        /*maxIndexKeyBatchCount=*/4, /*yieldEvery=*/4, /*withSnapshotIdSlot=*/true);
}

TEST_F(BatchedSimpleIndexScanStageTest, LargeBatchIsNotSplitByYields) {
    // A single batch covers every key. Even though the policy would yield on every check, the
    // stage reads the whole batch before checking.
    assertScanWithYields(
        /*maxIndexKeyBatchCount=*/kNumKeys, /*yieldEvery=*/1, /*withSnapshotIdSlot=*/true);
}

TEST_F(BatchedSimpleIndexScanStageTest, SaveAndRestoreBetweenBatches) {
    // A yield initiated by some other stage happens between calls to getNext(), with slots
    // accessible. The current batch must remain readable after the restore, and the next batch
    // must report the new snapshot id.
    auto ctx = makeCompileCtx();
    auto ridSlot = generateSlotId();
    auto snapshotIdSlot = generateSlotId();
    auto stage = makeStage(
        /*maxIndexKeyBatchCount=*/5,
        /*lowKey=*/1,
        /*highKey=*/kNumKeys,
        ridSlot,
        snapshotIdSlot,
        getYieldPolicy());
    prepareTree(ctx.get(), stage.get());
    auto ridAccessor = stage->getAccessor(*ctx, ridSlot);
    auto snapshotIdAccessor = stage->getAccessor(*ctx, snapshotIdSlot);

    ASSERT_EQ(stage->getNext(), PlanState::ADVANCED);
    ASSERT_EQ(getBlock(ridAccessor)->getVector(), ridsForKeys(1, 5));
    auto firstSnapshotId = getSnapshotId(snapshotIdAccessor);

    stage->saveState();
    shard_role_details::getRecoveryUnit(operationContext())->abandonSnapshot();
    stage->restoreState();

    ASSERT_EQ(getBlock(ridAccessor)->getVector(), ridsForKeys(1, 5));
    ASSERT_EQ(getSnapshotId(snapshotIdAccessor), firstSnapshotId);

    ASSERT_EQ(stage->getNext(), PlanState::ADVANCED);
    ASSERT_EQ(getBlock(ridAccessor)->getVector(), ridsForKeys(6, 10));
    ASSERT_NE(getSnapshotId(snapshotIdAccessor), firstSnapshotId);

    ASSERT_EQ(stage->getNext(), PlanState::ADVANCED);
    ASSERT_EQ(getBlock(ridAccessor)->getVector(), ridsForKeys(11, 12));
    ASSERT_EQ(stage->getNext(), PlanState::IS_EOF);
    stage->close();
}

TEST_F(BatchedSimpleIndexScanStageTest, ReusesBlockAndVectorStorageAcrossBatches) {
    // When the consumer only views the block, every batch should reuse the same block object and
    // the same vector buffer, so that the stage allocates its batch storage only once.
    auto ctx = makeCompileCtx();
    auto ridSlot = generateSlotId();
    auto stage = makeStage(/*maxIndexKeyBatchCount=*/5,
                           /*lowKey=*/1,
                           /*highKey=*/kNumKeys,
                           ridSlot,
                           /*snapshotIdSlot=*/boost::none,
                           getYieldPolicy());
    auto ridAccessor = prepareTree(ctx.get(), stage.get(), ridSlot);

    ASSERT_EQ(stage->getNext(), PlanState::ADVANCED);
    auto firstBlock = getBlock(ridAccessor);
    auto firstBuffer = firstBlock->getVector().data();

    for (auto&& expected : {ridsForKeys(6, 10), ridsForKeys(11, 12)}) {
        ASSERT_EQ(stage->getNext(), PlanState::ADVANCED);
        auto block = getBlock(ridAccessor);
        ASSERT_EQ(block, firstBlock);
        ASSERT_EQ(block->getVector().data(), firstBuffer);
        ASSERT_EQ(block->getVector(), expected);
    }
    ASSERT_EQ(stage->getNext(), PlanState::IS_EOF);
    stage->close();
}

TEST_F(BatchedSimpleIndexScanStageTest, ConsumerTakesOwnershipOfBlock) {
    // A consumer (such as the current 'UnorderedFetchStage') may move the block out of the slot
    // and keep it alive past the next getNext() call. The stage must not reuse or free a block
    // that it no longer owns.
    auto ctx = makeCompileCtx();
    auto ridSlot = generateSlotId();
    auto stage = makeStage(/*maxIndexKeyBatchCount=*/5,
                           /*lowKey=*/1,
                           /*highKey=*/kNumKeys,
                           ridSlot,
                           /*snapshotIdSlot=*/boost::none,
                           getYieldPolicy());
    auto ridAccessor = prepareTree(ctx.get(), stage.get(), ridSlot);

    std::vector<value::TagValueOwned> takenBlocks;
    std::vector<std::vector<int64_t>> expected{
        ridsForKeys(1, 5), ridsForKeys(6, 10), ridsForKeys(11, 12)};
    for (auto&& rids : expected) {
        ASSERT_EQ(stage->getNext(), PlanState::ADVANCED);
        takenBlocks.push_back(ridAccessor->copyOrMoveValue());
        ASSERT_EQ(getBlock(ridAccessor)->getVector(), rids);
    }
    ASSERT_EQ(stage->getNext(), PlanState::IS_EOF);
    stage->close();

    // Every block that the consumer took must still hold its own batch.
    for (size_t i = 0; i < expected.size(); ++i) {
        ASSERT(takenBlocks[i].tagIn(value::TypeTags::valueBlock));
        auto block = value::getValueBlock(takenBlocks[i].value())->as<value::Int64RecordIdBlock>();
        ASSERT(block);
        ASSERT_EQ(block->getVector(), expected[i]);
    }
}
}  // namespace
}  // namespace mongo::sbe
