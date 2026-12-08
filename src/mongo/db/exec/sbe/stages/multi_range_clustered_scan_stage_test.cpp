// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/exec/sbe/stages/multi_range_clustered_scan_stage.h"

#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/dbhelpers.h"
#include "mongo/db/exec/sbe/expressions/compile_ctx.h"
#include "mongo/db/exec/sbe/expressions/runtime_environment.h"
#include "mongo/db/exec/sbe/sbe_plan_stage_test.h"
#include "mongo/db/exec/sbe/stages/clustered_scan_stage_test_fixtures.h"
#include "mongo/db/exec/sbe/stages/exchange_gather.h"
#include "mongo/db/exec/sbe/stages/plan_stats.h"
#include "mongo/db/exec/sbe/stages/stages.h"
#include "mongo/db/exec/sbe/values/slot.h"
#include "mongo/db/exec/sbe/values/value.h"
#include "mongo/db/query/multiple_collection_accessor.h"
#include "mongo/db/query/record_id_bound.h"
#include "mongo/db/query/record_id_range.h"
#include "mongo/db/query/record_id_range_list.h"
#include "mongo/db/record_id_helpers.h"
#include "mongo/db/shard_role/shard_catalog/clustered_collection_util.h"
#include "mongo/db/shard_role/shard_catalog/collection.h"
#include "mongo/unittest/unittest.h"

#include <algorithm>
#include <memory>
#include <utility>
#include <vector>

#include <boost/none.hpp>
#include <boost/optional/optional.hpp>

namespace mongo::sbe {

class MultiRangeClusteredScanStageTest : public ClusteredScanStageTestFixture {
public:
    MultiRangeClusteredScanStageTest()
        : ClusteredScanStageTestFixture(NamespaceString::createNamespaceString_forTest(
              "testdb.multi_range_clustered_scan_stage")) {}

    /**
     * Builds a MultiRangeClusteredScanStage over 'colls' with the given 'rangeList'. The stage is
     * prepared via PlanStageTestFixture::prepareTree, so the returned stage is ready to use (with
     * an open cursor).
     *
     * The caller can then drive open()/getNext() directly to exercise behavior such as reOpen.
     * The recordId slot accessor is returned so tests can read the produced RecordIds.
     */
    struct PreparedStage {
        std::unique_ptr<PlanStage> stage;
        std::unique_ptr<CompileCtx> ctx;
        value::SlotAccessor* recordIdAccessor;
    };

    PreparedStage makeStage(const MultipleCollectionAccessor& colls,
                            RecordIdRangeList rangeList,
                            bool forward) {
        const value::SlotId resultSlot = generateSlotId();
        const value::SlotId recordIdSlot = generateSlotId();

        auto env = std::make_unique<RuntimeEnvironment>();

        std::unique_ptr<PlanStage> stage =
            std::make_unique<MultiRangeClusteredScanStage>(colls.getMainCollection()->uuid(),
                                                           _nss.dbName(),
                                                           resultSlot,
                                                           recordIdSlot,
                                                           /*snapshotIdSlot=*/boost::none,
                                                           /*indexIdentSlot=*/boost::none,
                                                           /*indexKeySlot=*/boost::none,
                                                           /*indexKeyPatternSlot=*/boost::none,
                                                           std::vector<std::string>{},
                                                           value::SlotVector{},
                                                           std::move(rangeList),
                                                           forward,
                                                           /*yieldPolicy=*/nullptr,
                                                           kEmptyPlanNodeId,
                                                           /*scanOpenCallback=*/nullptr,
                                                           /*participateInTrialRunTracking=*/false);

        auto ctx = makeCompileCtx(std::move(env));
        attachCollectionAcquisition(colls);
        auto* recordIdAccessor = prepareTree(ctx.get(), stage.get(), recordIdSlot);

        return PreparedStage{std::move(stage), std::move(ctx), recordIdAccessor};
    }

    // Run the stage to completion and return all RecordIds returned through 'recordIdAccessor'.
    static std::vector<RecordId> drain(PlanStage* stage, value::SlotAccessor* recordIdAccessor) {
        std::vector<RecordId> ids;
        for (auto state = stage->getNext(); state == PlanState::ADVANCED;
             state = stage->getNext()) {
            auto [tag, val] = recordIdAccessor->getViewOfValue();
            ASSERT_EQ(tag, value::TypeTags::RecordId);
            ids.push_back(*value::getRecordIdView(val));
        }
        return ids;
    }
};

// Test that reopening a multi-bound clustered collection scan
// correctly resets the cursor to the initial seek point.
TEST_F(MultiRangeClusteredScanStageTest, ReOpenNoStartBoundForward) {
    std::vector<BSONObj> docs;
    for (int i = 0; i < 8; ++i)
        docs.push_back(BSON("_id" << i));
    auto colls = createClusteredCollection(docs);

    auto rangeList = RecordIdRangeList::makeUnion({
        makeIntRange(boost::none, true, 3, true),  // (−∞, 3]  — no start bound for forward
        makeIntRange(5, true, 6, true),            // [5, 6]
    });
    ASSERT_EQ(rangeList.getRanges().size(), 2u);

    auto p = makeStage(colls, rangeList, /*forward=*/true);

    // First pass.
    auto first = drain(p.stage.get(), p.recordIdAccessor);
    std::vector<RecordId> expected;
    for (int i : {0, 1, 2, 3, 5, 6})
        expected.push_back(record_id_helpers::keyForElem(BSON("_id" << i).firstElement()));
    ASSERT_EQ(first, expected);

    // Now reOpen and drain again — must produce the same documents.
    p.stage->open(/*reOpen=*/true);
    auto second = drain(p.stage.get(), p.recordIdAccessor);
    ASSERT_EQ(second, expected);
}

// Same idea for the BACKWARD direction: when the first range traversed has an unbounded max,
// there's no initial seek and the cursor must still be reset on reOpen.
TEST_F(MultiRangeClusteredScanStageTest, ReOpenNoStartBoundBackward) {
    std::vector<BSONObj> docs;
    for (int i = 0; i < 8; ++i)
        docs.push_back(BSON("_id" << i));
    auto colls = createClusteredCollection(docs);

    auto rangeList = RecordIdRangeList::makeUnion({
        makeIntRange(0, true, 1, true),            // [0, 1]
        makeIntRange(4, true, boost::none, true),  // [4, +∞)  — no max bound (backward start)
    });
    ASSERT_EQ(rangeList.getRanges().size(), 2u);

    auto p = makeStage(colls, rangeList, /*forward=*/false);

    auto first = drain(p.stage.get(), p.recordIdAccessor);
    std::vector<RecordId> expected;
    for (int i : {7, 6, 5, 4, 1, 0})
        expected.push_back(record_id_helpers::keyForElem(BSON("_id" << i).firstElement()));
    ASSERT_EQ(first, expected);

    p.stage->open(/*reOpen=*/true);
    auto second = drain(p.stage.get(), p.recordIdAccessor);
    ASSERT_EQ(second, expected);
}

// Also test reOpen with a bounded start.
TEST_F(MultiRangeClusteredScanStageTest, ReOpenWithStartBoundForward) {
    std::vector<BSONObj> docs;
    for (int i = 0; i < 8; ++i)
        docs.push_back(BSON("_id" << i));
    auto colls = createClusteredCollection(docs);

    auto rangeList = RecordIdRangeList::makeUnion({
        makeIntRange(1, true, 3, true),  // [1, 3]
        makeIntRange(5, true, 6, true),  // [5, 6]
    });

    auto p = makeStage(colls, rangeList, /*forward=*/true);

    auto first = drain(p.stage.get(), p.recordIdAccessor);
    std::vector<RecordId> expected;
    for (int i : {1, 2, 3, 5, 6})
        expected.push_back(record_id_helpers::keyForElem(BSON("_id" << i).firstElement()));
    ASSERT_EQ(first, expected);

    p.stage->open(/*reOpen=*/true);
    auto second = drain(p.stage.get(), p.recordIdAccessor);
    ASSERT_EQ(second, expected);
}

TEST_F(MultiRangeClusteredScanStageTest, NumReadsCountsRecordsOutsideRangesForward) {
    std::vector<BSONObj> docs;
    for (int i = 0; i < 8; ++i)
        docs.push_back(BSON("_id" << i));
    auto colls = createClusteredCollection(docs);

    auto rangeList = RecordIdRangeList::makeUnion({
        makeIntRange(1, true, 3, true),  // [1, 3]
        makeIntRange(5, true, 6, true),  // [5, 6]
    });

    auto p = makeStage(colls, rangeList, /*forward=*/true);
    auto ids = drain(p.stage.get(), p.recordIdAccessor);
    ASSERT_EQ(ids.size(), 5u);

    // Reads 1, 2, 3, then 4 (between ranges), 5, 6, then 7 (past the last range).
    auto* stats = static_cast<const ScanStats*>(p.stage->getSpecificStats());
    ASSERT_EQ(stats->numReads, 7u);
}

TEST_F(MultiRangeClusteredScanStageTest, NumReadsCountsRecordsOutsideRangesBackward) {
    std::vector<BSONObj> docs;
    for (int i = 0; i < 8; ++i)
        docs.push_back(BSON("_id" << i));
    auto colls = createClusteredCollection(docs);

    auto rangeList = RecordIdRangeList::makeUnion({
        makeIntRange(0, true, 1, true),            // [0, 1]
        makeIntRange(4, true, boost::none, true),  // [4, +inf)
    });

    auto p = makeStage(colls, rangeList, /*forward=*/false);
    auto ids = drain(p.stage.get(), p.recordIdAccessor);
    ASSERT_EQ(ids.size(), 6u);

    // Reads 7, 6, 5, 4, then 3 (between ranges), 1, 0. The cursor then runs out, which is not a
    // read.
    auto* stats = static_cast<const ScanStats*>(p.stage->getSpecificStats());
    ASSERT_EQ(stats->numReads, 7u);
}

// Runs the stage under an ExchangeGather and checks that every record in the ranges is returned
// exactly once, whatever chunk of the collection it lands in.
class MultiRangeClusteredScanStageParallelTest : public MultiRangeClusteredScanStageTest {
public:
    void runParallel(bool forward) {
        // Enough documents for the random cursor to sample the boundaries of many more chunks
        // than there are threads.
        constexpr int kNumDocs = 500;
        std::vector<BSONObj> docs;
        for (int i = 0; i < kNumDocs; ++i) {
            docs.push_back(BSON("_id" << i));
        }
        auto colls = createClusteredCollection(docs);

        // Ranges that are small compared to the chunks, and one that spans many of them.
        auto rangeList = RecordIdRangeList::makeUnion({
            makeIntRange(boost::none, true, 10, true),
            makeIntRange(100, true, 103, false),
            makeIntRange(250, false, 400, true),
            makeIntRange(450, true, 452, true),
            makeIntRange(499, true, boost::none, true),
        });
        std::vector<RecordId> expected;
        for (int i = 0; i < kNumDocs; ++i) {
            if (i <= 10 || (i >= 100 && i < 103) || (i > 250 && i <= 400) ||
                (i >= 450 && i <= 452) || i >= 499) {
                expected.push_back(record_id_helpers::keyForElem(BSON("_id" << i).firstElement()));
            }
        }

        const value::SlotId recordIdSlot = generateSlotId();
        auto scan =
            std::make_unique<MultiRangeClusteredScanStage>(colls.getMainCollection()->uuid(),
                                                           _nss.dbName(),
                                                           /*recordSlot=*/boost::none,
                                                           recordIdSlot,
                                                           /*snapshotIdSlot=*/boost::none,
                                                           /*indexIdentSlot=*/boost::none,
                                                           /*indexKeySlot=*/boost::none,
                                                           /*indexKeyPatternSlot=*/boost::none,
                                                           std::vector<std::string>{},
                                                           value::SlotVector{},
                                                           std::move(rangeList),
                                                           forward,
                                                           /*yieldPolicy=*/nullptr,
                                                           kEmptyPlanNodeId,
                                                           /*scanOpenCallback=*/nullptr,
                                                           /*participateInTrialRunTracking=*/false);
        auto root = makeS<ExchangeGather>(std::move(scan),
                                          value::SlotVector{recordIdSlot},
                                          /*dop=*/4,
                                          getYieldPolicy(),
                                          kEmptyPlanNodeId,
                                          /*participateInTrialRunTracking=*/false);

        auto ctx = makeCompileCtx();
        attachCollectionAcquisition(colls);
        auto* accessor = prepareTree(ctx.get(), root.get(), recordIdSlot);

        // Drain the plan directly rather than through getAllResults(), which yields between
        // calls: ExchangeGather does not support yielding over a collection scan yet.
        auto results = drain(root.get(), accessor);
        // Which chunks end up where is random, so only bound the number of reads. Every returned
        // record was read, and the gaps between the ranges force reads of records outside of them.
        // A record is read at most once, so a chunk boundary must not be counted by both chunks.
        const auto numReads =
            calculateNumberOfReads(root->getStats(/*includeDebugInfo=*/false).get());
        root->close();
        ASSERT_GT(numReads, expected.size());
        ASSERT_LTE(numReads, static_cast<size_t>(kNumDocs));

        // Records come back in no particular order.
        std::sort(results.begin(), results.end());
        ASSERT_EQ(results, expected);
    }
};

TEST_F(MultiRangeClusteredScanStageParallelTest, ParallelForward) {
    runParallel(/*forward=*/true);
}

TEST_F(MultiRangeClusteredScanStageParallelTest, ParallelBackward) {
    runParallel(/*forward=*/false);
}

}  // namespace mongo::sbe
