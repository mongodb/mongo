// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/dbhelpers.h"
#include "mongo/db/exec/sbe/expressions/compile_ctx.h"
#include "mongo/db/exec/sbe/sbe_plan_stage_test.h"
#include "mongo/db/exec/sbe/stages/stages.h"
#include "mongo/db/exec/sbe/stages/unordered_fetch.h"
#include "mongo/db/exec/sbe/values/block_interface.h"
#include "mongo/db/exec/sbe/values/slot.h"
#include "mongo/db/exec/sbe/values/value.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/query/multiple_collection_accessor.h"
#include "mongo/db/record_id.h"
#include "mongo/db/repl/storage_interface.h"
#include "mongo/db/shard_role/shard_catalog/catalog_raii.h"
#include "mongo/db/shard_role/shard_catalog/collection.h"
#include "mongo/db/shard_role/shard_catalog/collection_options.h"
#include "mongo/db/shard_role/transaction_resources.h"
#include "mongo/db/storage/recovery_unit.h"
#include "mongo/db/storage/write_unit_of_work.h"
#include "mongo/unittest/unittest.h"

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <ostream>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace mongo::sbe {
namespace {
using namespace std::literals::string_view_literals;

// When a 'int64_t' or 'std::vector<int64_t>' block of record ids is followed by a simulated yield,
// the mock index scan abandons the current snapshot, as if it had yielded.
struct SimulatedYield {};

// Each input to the 'UnorderedFetchStage' is a single record id, a block of record ids, or a
// simulated yield.
using RecordIdInput = std::variant<int64_t, std::vector<int64_t>, SimulatedYield>;

// A document fetched by the stage, identified by its record id, along with the value that the stage
// reported in its 'indexEntryAndDocumentSnapshotsMatch' slot for it.
struct FetchedDoc {
    // Implicit so that tests that don't care about snapshots can list expected record ids as plain
    // integers, which are expected to have matching snapshots.
    FetchedDoc(int64_t rid, bool snapshotsMatch = true)
        : rid(rid), snapshotsMatch(snapshotsMatch) {}

    bool operator==(const FetchedDoc&) const = default;

    friend std::ostream& operator<<(std::ostream& os, const FetchedDoc& doc) {
        return os << "{rid: " << doc.rid << ", snapshotsMatch: " << doc.snapshotsMatch << "}";
    }

    int64_t rid;
    bool snapshotsMatch;
};

// The fetched documents grouped by the batch that they were part of.
using Batches = std::vector<std::vector<FetchedDoc>>;

// Returns documents with the given record ids that were read from a different snapshot than their
// index entries.
std::vector<FetchedDoc> mismatched(std::initializer_list<int64_t> rids) {
    std::vector<FetchedDoc> docs;
    for (auto rid : rids) {
        docs.emplace_back(rid, false);
    }
    return docs;
}

/**
 * Simulates a 'BatchedSimpleIndexScanStage' by producing a predetermined sequence of record ids in
 * its output slot. Each call to getNext() produces either a single RecordId or an
 * 'Int64RecordIdBlock', depending on the corresponding input. Like the real index scan, the output
 * accessor owns the value, which gets freed on the next call to getNext(), so a parent that uses a
 * block after calling getNext() again reads freed memory.
 *
 * An input of type 'SimulatedYield' makes the stage abandon the operation's snapshot, as if the
 * scan yielded. A yield is processed as soon as the output before it has been produced, so it
 * happens before getNext() returns that output, which is how a yield between a child read and the
 * parent's use of the result looks to the parent. A yield at the start of the inputs is processed
 * by the first getNext().
 *
 * The stage also exposes the id of the operation's current snapshot in the 'snapshotSlot' with each
 * output, taken before processing the yields that follow it.
 */
class MockRecordIdSourceStage final : public PlanStage {
public:
    MockRecordIdSourceStage(std::vector<RecordIdInput> inputs,
                            value::SlotId outSlot,
                            PlanNodeId nodeId,
                            value::SlotId snapshotSlot)
        : PlanStage("mock_rid_source"sv, nullptr, nodeId, false),
          _inputs(std::move(inputs)),
          _outSlot(outSlot),
          _snapshotSlot(snapshotSlot) {}

    std::unique_ptr<PlanStage> clone() const final {
        return std::make_unique<MockRecordIdSourceStage>(
            _inputs, _outSlot, _commonStats.nodeId, _snapshotSlot);
    }

    void prepare(CompileCtx& ctx) final {}

    value::SlotAccessor* getAccessor(CompileCtx& ctx, value::SlotId slot) final {
        if (slot == _outSlot) {
            return &_outAccessor;
        }
        if (slot == _snapshotSlot) {
            return &_snapshotAccessor;
        }
        return ctx.getAccessor(slot);
    }

    void open(bool reOpen) final {
        _commonStats.opens++;
        _position = 0;
        _outAccessor.reset();
    }

    PlanState getNext() final {
        // Free the previous output before producing the next one.
        _outAccessor.reset();

        // Process any simulated yields at the start of the inputs.
        processSimulatedYields();

        if (_position == _inputs.size()) {
            return trackPlanState(PlanState::IS_EOF);
        }

        _snapshotAccessor.reset(
            value::TypeTags::NumberInt64,
            value::bitcastFrom<uint64_t>(
                shard_role_details::getRecoveryUnit(_opCtx)->getSnapshotId().toNumber()));

        const auto& input = _inputs[_position++];
        if (const auto* rid = std::get_if<int64_t>(&input)) {
            _outAccessor.reset(value::TagValueOwned::fromRaw(value::makeNewRecordId(*rid)));
        } else {
            auto block =
                std::make_unique<value::Int64RecordIdBlock>(std::get<std::vector<int64_t>>(input));
            _outAccessor.reset(value::TagValueOwned::fromRaw(
                value::TypeTags::valueBlock,
                value::bitcastFrom<value::ValueBlock*>(block.release())));
        }

        // Yield after producing this output but before returning it.
        processSimulatedYields();

        return trackPlanState(PlanState::ADVANCED);
    }

    void close() final {
        trackClose();
        _outAccessor.reset();
    }

    std::unique_ptr<PlanStageStats> getStats(bool includeDebugInfo) const final {
        return std::make_unique<PlanStageStats>(_commonStats);
    }

    const SpecificStats* getSpecificStats() const final {
        return nullptr;
    }

    void doDebugPrint(std::vector<DebugPrinter::Block>&, DebugPrintInfo&) const final {}

    size_t estimateCompileTimeSize() const final {
        return sizeof(*this);
    }

protected:
    void doSaveState() final {}
    void doRestoreState() final {}

private:
    void processSimulatedYields() {
        while (_position < _inputs.size() &&
               std::holds_alternative<SimulatedYield>(_inputs[_position])) {
            shard_role_details::getRecoveryUnit(_opCtx)->abandonSnapshot();
            ++_position;
        }
    }

    const std::vector<RecordIdInput> _inputs;
    const value::SlotId _outSlot;
    const value::SlotId _snapshotSlot;

    value::OwnedValueAccessor _outAccessor;
    value::OwnedValueAccessor _snapshotAccessor;
    size_t _position{0};
};

class UnorderedFetchStageTest : public PlanStageTestFixture {
public:
    // The test fixture creates a collection with documents {_id: i, a: 100 * i} for i in the range
    // [1, kNumDocs], where each document with _id i has record id i.
    static constexpr int kNumDocs = 20;

    static int64_t fieldValueForRid(int64_t rid) {
        return rid * 100;
    }

    /**
     * Runs the fetch stage 'root' to completion and groups the fetched record ids by the batch that
     * they were part of, using the stage's count of batches to detect when a new batch begins. The
     * 'accessors' are for the stage's record id, result, "a" field, and
     * 'indexEntryAndDocumentSnapshotsMatch' slots, in that order.
     */
    static Batches runFetch(PlanStage* root, const std::vector<value::SlotAccessor*>& accessors) {
        auto numBatches = [&] {
            return root->getStats(true /* includeDebugInfo */)
                ->debugInfo["batches"]
                .safeNumberLong();
        };

        Batches batches;
        const auto initialBatches = numBatches();
        while (root->getNext() == PlanState::ADVANCED) {
            auto [ridTag, ridVal] = accessors[0]->getViewOfValue();
            ASSERT_EQ(ridTag, value::TypeTags::RecordId);
            const auto rid = value::getRecordIdView(ridVal)->getLong();

            auto [resultTag, resultVal] = accessors[1]->getViewOfValue();
            ASSERT_EQ(resultTag, value::TypeTags::bsonObject);
            BSONObj result(value::bitcastTo<const char*>(resultVal));
            ASSERT_EQ(result["_id"].numberLong(), rid);

            auto [fieldTag, fieldVal] = accessors[2]->getViewOfValue();
            ASSERT_EQ(fieldTag, value::TypeTags::NumberInt64);
            ASSERT_EQ(value::bitcastTo<int64_t>(fieldVal), fieldValueForRid(rid));

            const auto batchIndex = numBatches() - initialBatches - 1;
            ASSERT_GTE(batchIndex, 0);
            ASSERT_LTE(batchIndex, static_cast<long long>(batches.size()));
            if (batchIndex == static_cast<long long>(batches.size())) {
                batches.emplace_back();
            }
            auto [matchTag, matchVal] = accessors[3]->getViewOfValue();
            ASSERT_EQ(matchTag, value::TypeTags::Boolean);

            batches.back().emplace_back(rid, value::bitcastTo<bool>(matchVal));
        }
        return batches;
    }

    NamespaceString createAndPopulateCollection() {
        auto nss =
            NamespaceString::createNamespaceString_forTest("testdb.sbe_unordered_fetch_test");
        auto opCtx = operationContext();

        ASSERT_OK(storageInterface()->createCollection(opCtx, nss, CollectionOptions()));
        {
            std::vector<BSONObj> docs;
            for (int i = 1; i <= kNumDocs; ++i) {
                docs.push_back(BSON("_id" << i << "a" << fieldValueForRid(i)));
            }

            AutoGetCollection autoColl(opCtx, nss, MODE_IX);
            WriteUnitOfWork wuow(opCtx);
            ASSERT_OK(Helpers::insert(opCtx, *autoColl, docs));
            wuow.commit();
        }
        return nss;
    }

    /**
     * Builds an 'UnorderedFetchStage' over a freshly populated collection whose child is a mock
     * that emits record ids from the given 'inputs' vector, prepares it, and calls 'body' with the
     * stage and its accessors, which are for the stage's record id, result, "a" field, and
     * 'indexEntryAndDocumentSnapshotsMatch' slots, in that order.
     */
    template <typename Body>
    void withFetchStage(size_t maxRecordIdBatchCount,
                        std::vector<RecordIdInput> inputs,
                        Body&& body) {
        auto nss = createAndPopulateCollection();
        auto opCtx = operationContext();

        auto coll = acquireCollection(
            opCtx,
            CollectionAcquisitionRequest::fromOpCtx(opCtx, nss, AcquisitionPrerequisites::kRead),
            MODE_IS);
        MultipleCollectionAccessor mca(coll);
        attachCollectionAcquisition(mca);

        auto seekSlot = generateSlotId();
        auto resultSlot = generateSlotId();
        auto recordIdSlot = generateSlotId();
        auto fieldSlot = generateSlotId();
        auto snapshotIdSlot = generateSlotId();
        auto matchSlot = generateSlotId();
        auto stage = makeS<UnorderedFetchStage>(
            makeS<MockRecordIdSourceStage>(
                std::move(inputs), seekSlot, kEmptyPlanNodeId, snapshotIdSlot),
            coll.uuid(),
            nss.dbName(),
            seekSlot,
            resultSlot,
            recordIdSlot,
            snapshotIdSlot,
            matchSlot,
            std::vector<std::string>{"a"},
            value::SlotVector{fieldSlot},
            maxRecordIdBatchCount,
            getYieldPolicy(),
            kEmptyPlanNodeId);

        _outputSlots = value::SlotVector{recordIdSlot, resultSlot, fieldSlot, matchSlot};
        auto ctx = makeCompileCtx();
        auto accessors = prepareTree(ctx.get(), stage.get(), _outputSlots);
        body(*stage, accessors);
        stage->close();
    }

    /**
     * Fetches the documents for the record ids produced by a mock child stage that emits the
     * given 'inputs' and checks that the fetched documents match the 'expected' values, with one
     * inner vector per batch. The mock child reports its snapshot id with each output, and the
     * stage reports whether it matches the snapshot that each document was read from. The fetch
     * runs three times: on the freshly opened stage, again after closing and reopening it, and
     * again on a clone of it.
     */
    void assertFetch(size_t maxRecordIdBatchCount,
                     std::vector<RecordIdInput> inputs,
                     const Batches& expected) {
        withFetchStage(
            maxRecordIdBatchCount, std::move(inputs), [&](PlanStage& stage, auto& accessors) {
                // First fetch, on the freshly opened stage.
                ASSERT_EQ(runFetch(&stage, accessors), expected);

                // Second fetch, after closing and reopening the stage.
                stage.close();
                stage.open(false);
                ASSERT_EQ(runFetch(&stage, accessors), expected);
                stage.close();

                // Third fetch, on a clone of the stage.
                auto cloneCtx = makeCompileCtx();
                auto clone = stage.clone();
                auto cloneAccessors = prepareTree(cloneCtx.get(), clone.get(), _outputSlots);
                ASSERT_EQ(runFetch(clone.get(), cloneAccessors), expected);
                clone->close();
            });
    }

    value::SlotVector _outputSlots;
};

TEST_F(UnorderedFetchStageTest, NoInput) {
    assertFetch(/*maxRecordIdBatchCount=*/4, {}, Batches{});
}

TEST_F(UnorderedFetchStageTest, SingleRecordIdsFewerThanBatchCount) {
    assertFetch(
        /*maxRecordIdBatchCount=*/4, {int64_t{7}, int64_t{3}, int64_t{5}}, Batches{{3, 5, 7}});
}

TEST_F(UnorderedFetchStageTest, SingleRecordIdsEvenMultipleOfBatchCount) {
    assertFetch(/*maxRecordIdBatchCount=*/4,
                {int64_t{9},
                 int64_t{2},
                 int64_t{14},
                 int64_t{1},
                 int64_t{20},
                 int64_t{6},
                 int64_t{11},
                 int64_t{8}},
                Batches{{1, 2, 9, 14}, {6, 8, 11, 20}});
}

TEST_F(UnorderedFetchStageTest, SingleRecordIdsShortFinalBatch) {
    assertFetch(
        /*maxRecordIdBatchCount=*/3,
        {int64_t{9}, int64_t{2}, int64_t{14}, int64_t{1}, int64_t{20}, int64_t{6}, int64_t{11}},
        Batches{{2, 9, 14}, {1, 6, 20}, {11}});
}

TEST_F(UnorderedFetchStageTest, SingleRecordIdsBatchCountOne) {
    assertFetch(/*maxRecordIdBatchCount=*/1,
                {int64_t{9}, int64_t{2}, int64_t{14}},
                Batches{{9}, {2}, {14}});
}

TEST_F(UnorderedFetchStageTest, BlockSmallerThanBatchCount) {
    assertFetch(
        /*maxRecordIdBatchCount=*/8, {std::vector<int64_t>{12, 4, 17}}, Batches{{4, 12, 17}});
}

TEST_F(UnorderedFetchStageTest, BatchCountEqualToBlockSize) {
    assertFetch(/*maxRecordIdBatchCount=*/3,
                {std::vector<int64_t>{12, 4, 17},
                 std::vector<int64_t>{3, 19, 8},
                 std::vector<int64_t>{10, 1, 15}},
                Batches{{4, 12, 17}, {3, 8, 19}, {1, 10, 15}});
}

TEST_F(UnorderedFetchStageTest, BatchCountEvenMultipleOfBlockSize) {
    // Each batch consists of exactly two blocks.
    assertFetch(/*maxRecordIdBatchCount=*/6,
                {std::vector<int64_t>{12, 4, 17},
                 std::vector<int64_t>{3, 19, 8},
                 std::vector<int64_t>{10, 1, 15},
                 std::vector<int64_t>{6, 20, 2}},
                Batches{{3, 4, 8, 12, 17, 19}, {1, 2, 6, 10, 15, 20}});
}

TEST_F(UnorderedFetchStageTest, BatchCountEvenMultipleOfBlockSizeShortFinalBlock) {
    // The final block is smaller than the others, as when an index scan reaches the end of its
    // bounds partway through a block, so the final batch is not full.
    assertFetch(/*maxRecordIdBatchCount=*/6,
                {std::vector<int64_t>{12, 4, 17},
                 std::vector<int64_t>{3, 19, 8},
                 std::vector<int64_t>{10, 1, 15},
                 std::vector<int64_t>{6}},
                Batches{{3, 4, 8, 12, 17, 19}, {1, 6, 10, 15}});
}

TEST_F(UnorderedFetchStageTest, BatchCountNotMultipleOfBlockSize) {
    // Blocks of 4 record ids split across batches of 6.
    assertFetch(/*maxRecordIdBatchCount=*/6,
                {std::vector<int64_t>{12, 4, 17, 9},
                 std::vector<int64_t>{3, 19, 8, 14},
                 std::vector<int64_t>{10, 1, 15, 5},
                 std::vector<int64_t>{6, 20, 2, 18}},
                Batches{{3, 4, 9, 12, 17, 19}, {1, 5, 8, 10, 14, 15}, {2, 6, 18, 20}});
}

TEST_F(UnorderedFetchStageTest, BatchCountSmallerThanBlockSize) {
    // Each block of 5 record ids spans multiple batches of 2.
    assertFetch(/*maxRecordIdBatchCount=*/2,
                {std::vector<int64_t>{12, 4, 17, 9, 3}, std::vector<int64_t>{19, 8, 14, 10, 1}},
                Batches{{4, 12}, {9, 17}, {3, 19}, {8, 14}, {1, 10}});
}

TEST_F(UnorderedFetchStageTest, BatchCountOneWithBlocks) {
    assertFetch(/*maxRecordIdBatchCount=*/1,
                {std::vector<int64_t>{12, 4}, std::vector<int64_t>{17}},
                Batches{{12}, {4}, {17}});
}

TEST_F(UnorderedFetchStageTest, InterleavedSingleRecordIdsAndBlocksEvenBatches) {
    // Each batch consists of one block of 3 and one single record id.
    assertFetch(/*maxRecordIdBatchCount=*/4,
                {std::vector<int64_t>{12, 4, 17},
                 int64_t{2},
                 int64_t{19},
                 std::vector<int64_t>{3, 11, 8},
                 std::vector<int64_t>{10, 1, 15},
                 int64_t{5}},
                Batches{{2, 4, 12, 17}, {3, 8, 11, 19}, {1, 5, 10, 15}});
}

TEST_F(UnorderedFetchStageTest, InterleavedSingleRecordIdsAndBlocksSplitBlocks) {
    // Blocks get split across batch boundaries with single record ids in between them.
    assertFetch(/*maxRecordIdBatchCount=*/4,
                {int64_t{20},
                 std::vector<int64_t>{12, 4, 17, 9, 3},
                 int64_t{2},
                 int64_t{19},
                 std::vector<int64_t>{7, 11, 8},
                 int64_t{5},
                 std::vector<int64_t>{10, 1}},
                Batches{{4, 12, 17, 20}, {2, 3, 9, 19}, {5, 7, 8, 11}, {1, 10}});
}
TEST_F(UnorderedFetchStageTest, SnapshotsMatchWhenNothingChanges) {
    assertFetch(/*maxRecordIdBatchCount=*/4,
                {std::vector<int64_t>{12, 4, 17}, int64_t{2}},
                Batches{{2, 4, 12, 17}});
}

TEST_F(UnorderedFetchStageTest, ChildSnapshotChangeMidBatchAffectsOnlyThatBatch) {
    // The child yields between the first and second blocks, so it reports a different snapshot for
    // the second block than for the first. Documents from the whole first batch (blocks one and
    // two) should set the 'indexEntryAndDocumentSnapshotsMatch' slot to false. The second batch
    // starts on the new snapshot and should report matching snapshots.
    assertFetch(/*maxRecordIdBatchCount=*/6,
                {std::vector<int64_t>{12, 4, 17},
                 SimulatedYield{},
                 std::vector<int64_t>{3, 19, 8},
                 std::vector<int64_t>{10, 1, 15},
                 std::vector<int64_t>{6, 20, 2}},
                Batches{mismatched({3, 4, 8, 12, 17, 19}), {1, 2, 6, 10, 15, 20}});
}

TEST_F(UnorderedFetchStageTest, ChildYieldAfterLastBlockMakesDocumentSnapshotsMismatch) {
    // The batch is not full after reading the block, so the stage calls the child again. The child
    // yields and then reports EOF, so the documents are read from a newer snapshot than the one the
    // record ids came from, even though the child never reported a different snapshot id.
    assertFetch(/*maxRecordIdBatchCount=*/8,
                {std::vector<int64_t>{12, 4, 17, 9}, SimulatedYield{}},
                Batches{mismatched({4, 9, 12, 17})});
}

TEST_F(UnorderedFetchStageTest, PendingIdsFromEarlierSnapshotDoNotMatch) {
    // The child yields right after producing the first block, so the block's snapshot id still
    // matches the snapshot that the first batch started on, but all of its ids are read from the
    // new snapshot. The ids left over from the first block in later batches (which start on the new
    // snapshot) must not be reported as matching either, even though the child never reports a
    // mismatch while those batches are being filled. The ids from the second block, which was read
    // after the yield, match once they are in a batch that contains no older ids.
    assertFetch(
        /*maxRecordIdBatchCount=*/2,
        {std::vector<int64_t>{12, 4, 17, 9, 3}, SimulatedYield{}, std::vector<int64_t>{19, 8}},
        Batches{mismatched({4, 12}), mismatched({9, 17}), mismatched({3, 19}), {8}});
}

// Record ids past 'kNumDocs' have no document, as if an index entry referred to a deleted record.
constexpr int64_t kMissingRid = UnorderedFetchStageTest::kNumDocs + 5;

TEST_F(UnorderedFetchStageTest, MissingRecordWithPrepareConflictsEnforcedReportsCorruption) {
    shard_role_details::getRecoveryUnit(operationContext())
        ->setPrepareConflictBehavior(PrepareConflictBehavior::block);

    withFetchStage(/*maxRecordIdBatchCount=*/4,
                   {std::vector<int64_t>{3, kMissingRid, 7}},
                   [&](PlanStage& stage, auto& accessors) {
                       // The stage logs the corruption message (id 13675403) and then throws with
                       // the same message as the reason. 'LogCaptureGuard' does not capture
                       // messages that assert after logging, so check the exception instead.
                       ASSERT_THROWS_WITH_CHECK(
                           runFetch(&stage, accessors), DBException, [](const DBException& ex) {
                               ASSERT_EQ(ex.code(), ErrorCodes::DataCorruptionDetected);
                               ASSERT_STRING_CONTAINS(ex.reason(),
                                                      "Erroneous index key found with reference "
                                                      "to non-existent record id");
                           });
                   });
}

TEST_F(UnorderedFetchStageTest, MissingRecordWithPrepareConflictsIgnoredIsSkipped) {
    shard_role_details::getRecoveryUnit(operationContext())
        ->setPrepareConflictBehavior(PrepareConflictBehavior::ignoreAndAllowWrites);

    // The missing record is assumed to be an effect of a prepared transaction, so the stage skips
    // it instead of reporting corruption.
    assertFetch(
        /*maxRecordIdBatchCount=*/4, {std::vector<int64_t>{3, kMissingRid, 7}}, Batches{{3, 7}});
}
}  // namespace
}  // namespace mongo::sbe
