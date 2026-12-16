// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

/**
 * This file contains tests for mongo/db/exec/sort.cpp
 */

#include "mongo/db/exec/classic/sort.h"

#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/json.h"
#include "mongo/bson/simple_bsonobj_comparator.h"
#include "mongo/db/exec/classic/queued_data_stage.h"
#include "mongo/db/exec/classic/sort_key_generator.h"
#include "mongo/db/exec/document_value/document.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/pipeline/expression_context_builder.h"
#include "mongo/db/query/collation/collator_factory_interface.h"
#include "mongo/db/query/collation/collator_factory_mock.h"
#include "mongo/db/query/collation/collator_interface.h"
#include "mongo/db/query/collation/collator_interface_mock.h"
#include "mongo/db/query/plan_yield_policy_impl.h"
#include "mongo/db/service_context.h"
#include "mongo/db/service_context_d_test_fixture.h"
#include "mongo/db/shard_role/lock_manager/d_concurrency.h"
#include "mongo/db/storage/snapshot.h"
#include "mongo/db/storage/write_unit_of_work.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/temp_dir.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/str.h"

#include <algorithm>
#include <memory>
#include <utility>
#include <vector>


using namespace mongo;

namespace {

static const NamespaceString kNss = NamespaceString::createNamespaceString_forTest("db.dummy");

// Returns unowned BSON documents and changes the current document's string value when saved.
// This makes any attempt to retain the input across a yield without owning it observable.
class PoisonOnSaveStage final : public PlanStage {
public:
    PoisonOnSaveStage(ExpressionContext* expCtx, WorkingSet* ws, std::vector<std::string> docs)
        : PlanStage("poison_on_save", expCtx), _ws(ws), _docs(std::move(docs)) {}

    StageState doWork(WorkingSetID* out) final {
        if (isEOF()) {
            return PlanStage::IS_EOF;
        }

        auto id = _ws->allocate();
        auto* member = _ws->get(id);
        member->doc = {SnapshotId(), Document{BSONObj(_docs[_next].data())}};
        member->transitionToRecordIdAndObj();
        ++_next;
        *out = id;
        return PlanStage::ADVANCED;
    }

    bool isEOF() const final {
        return _next == _docs.size();
    }

    StageType stageType() const final {
        return STAGE_QUEUED_DATA;
    }

    std::unique_ptr<PlanStageStats> getStats() final {
        return nullptr;
    }

    const SpecificStats* getSpecificStats() const final {
        return nullptr;
    }

protected:
    void doSaveState() final {
        if (_next == 0) {
            return;
        }

        BSONObj current(_docs[_next - 1].data());
        auto element = current.getField("a");
        std::fill_n(const_cast<char*>(element.value()), element.valuestrsize() - 1, 'z');
    }

private:
    WorkingSet* _ws;
    std::vector<std::string> _docs;
    size_t _next = 0;
};

class SortStageDefaultTest : public ServiceContextMongoDTest {
public:
    static constexpr uint64_t kMaxMemoryUsageBytes = 1024u * 1024u;

    Options makeServiceContextOptions() override {
        return ServiceContextMongoDTest::makeServiceContextOptions().useMockClock(true);
    }

    void setUp() override {
        ServiceContextMongoDTest::setUp();
        _opCtx = makeOperationContext();
        CollatorFactoryInterface::set(getServiceContext(), std::make_unique<CollatorFactoryMock>());
    }

    OperationContext* opCtx() {
        return _opCtx.get();
    }

    void assertSortFinalizationIsInterruptible(uint64_t limit,
                                               bool cancel = true,
                                               bool reattach = false) {
        WorkingSet ws;
        auto expCtx = ExpressionContextBuilder{}.opCtx(opCtx()).ns(kNss).build();
        auto input = std::make_unique<QueuedDataStage>(expCtx.get(), &ws);
        constexpr int kDocuments = 16384;
        for (int i = kDocuments; i > 0; --i) {
            auto id = ws.allocate();
            auto* member = ws.get(id);
            member->doc = {SnapshotId(), Document{{"a", i}}};
            member->transitionToOwnedObj();
            input->pushBack(id);
        }
        SortStageDefault sort(expCtx,
                              &ws,
                              SortPattern{BSON("a" << 1), expCtx},
                              limit,
                              16 * 1024 * 1024,
                              false,
                              std::move(input));
        WorkingSetID id = WorkingSet::INVALID_ID;
        for (int i = 0; i < kDocuments; ++i) {
            ASSERT_EQ(sort.work(&id), PlanStage::NEED_TIME);
        }

        if (reattach) {
            auto client = getServiceContext()->getService()->makeClient("sort-getmore");
            auto newOpCtx = client->makeOperationContext();
            sort.detachFromOperationContext();
            sort.reattachToOperationContext(newOpCtx.get());
            newOpCtx->markKilled();
            ASSERT_THROWS_CODE(sort.work(&id), DBException, ErrorCodes::Interrupted);
            sort.detachFromOperationContext();
            sort.reattachToOperationContext(opCtx());
            return;
        }

        if (cancel) {
            // Cancellation arrives after loading, so only final sorting can acknowledge it.
            opCtx()->markKilled();
            ASSERT_THROWS_CODE(sort.work(&id), DBException, ErrorCodes::Interrupted);
        } else {
            auto checksBefore = opCtx()->numInterruptChecks();
            ASSERT_EQ(sort.work(&id), PlanStage::NEED_TIME);
            // A boundary check alone would still leave the bulk sort check-free.
            ASSERT_GT(opCtx()->numInterruptChecks() - checksBefore, 1);
        }
    }

    void assertSortYieldsDuringFinalization(uint64_t maxMemoryUsageBytes,
                                            bool allowDiskUse,
                                            bool insideWriteUnitOfWork = false) {
        WorkingSet ws;
        auto expCtx =
            ExpressionContextBuilder{}.opCtx(opCtx()).ns(kNss).allowDiskUse(allowDiskUse).build();
        unittest::TempDir tempDir("SortStageDefaultTest");
        expCtx->setTempDir(tempDir.path());
        auto input = std::make_unique<QueuedDataStage>(expCtx.get(), &ws);
        constexpr int kDocuments = 16384;
        for (int i = kDocuments; i > 0; --i) {
            auto id = ws.allocate();
            auto* member = ws.get(id);
            member->doc = {SnapshotId(), Document{{"a", i}}};
            member->transitionToOwnedObj();
            input->pushBack(id);
        }
        SortStageDefault sort(expCtx,
                              &ws,
                              SortPattern{BSON("a" << 1), expCtx},
                              0,
                              maxMemoryUsageBytes,
                              false,
                              std::move(input));

        Lock::GlobalLock globalLock(opCtx(), MODE_IS);
        unittest::ServerParameterGuard yieldIterations("internalQueryExecYieldIterations", 1);
        PlanYieldPolicyClassicTrialPeriod yieldPolicy(
            opCtx(), &sort, PlanYieldPolicy::YieldPolicy::YIELD_AUTO, nullptr);
        sort.attachNewYieldPolicy(&yieldPolicy);

        WorkingSetID id = WorkingSet::INVALID_ID;
        for (int i = 0; i < kDocuments; ++i) {
            ASSERT_EQ(sort.work(&id), PlanStage::NEED_TIME);
        }
        if (!allowDiskUse) {
            // No-limit insertion performs no comparisons, so there is no yield opportunity yet.
            ASSERT_EQ(sort.getCommonStats()->yields, 0);
        }

        const auto yieldsBeforeFinalization = sort.getCommonStats()->yields;
        if (insideWriteUnitOfWork) {
            WriteUnitOfWork wuow{opCtx()};
            ASSERT_EQ(sort.work(&id), PlanStage::NEED_TIME);
            ASSERT_EQ(sort.getCommonStats()->yields, yieldsBeforeFinalization);
            wuow.commit();
        } else {
            // The EOF call performs final sorting and constructs the spilled-result iterator.
            ASSERT_EQ(sort.work(&id), PlanStage::NEED_TIME);
            const auto yieldsAfterFinalization = sort.getCommonStats()->yields;
            ASSERT_GT(yieldsAfterFinalization, yieldsBeforeFinalization);
            if (allowDiskUse) {
                ASSERT_GT(sort.spilledKeyValuePairsForTest(), 0);
            }
        }

        // PlanExecutorImpl checks the yield policy before every work() call, so result draining
        // does not require a separate merge-internal yield.
        int expected = 1;
        PlanStage::StageState state = PlanStage::NEED_TIME;
        while ((state = sort.work(&id)) == PlanStage::ADVANCED) {
            ASSERT_EQ(ws.get(id)->doc.value().toBson()["a"].numberInt(), expected++);
        }
        ASSERT_EQ(state, PlanStage::IS_EOF);
        ASSERT_EQ(expected, kDocuments + 1);
    }

    void assertLimitOneYieldOwnsActiveInput(bool useSimpleSort) {
        // The checker fires on the 4096th comparison. The final document is the only yielded input
        // and remains as the winning result, so corruption during save cannot be masked later.
        constexpr int kDocuments = 4097;
        std::vector<std::string> docs;
        docs.reserve(kDocuments);
        for (int i = kDocuments; i > 0; --i) {
            BSONObjBuilder bob;
            bob.append("a", fmt::format("{:05}-heap-backed-input", i));
            auto obj = bob.obj();
            docs.emplace_back(obj.objdata(), obj.objsize());
        }

        WorkingSet ws;
        auto expCtx = ExpressionContextBuilder{}.opCtx(opCtx()).ns(kNss).build();
        auto input = std::make_unique<PoisonOnSaveStage>(expCtx.get(), &ws, std::move(docs));
        std::unique_ptr<SortStage> sort;
        if (useSimpleSort) {
            sort = std::make_unique<SortStageSimple>(expCtx,
                                                     &ws,
                                                     SortPattern{BSON("a" << 1), expCtx},
                                                     1,
                                                     16 * 1024 * 1024,
                                                     false,
                                                     std::move(input));
        } else {
            sort = std::make_unique<SortStageDefault>(expCtx,
                                                      &ws,
                                                      SortPattern{BSON("a" << 1), expCtx},
                                                      1,
                                                      16 * 1024 * 1024,
                                                      false,
                                                      std::move(input));
        }

        Lock::GlobalLock globalLock(opCtx(), MODE_IS);
        unittest::ServerParameterGuard yieldPeriod("internalQueryExecYieldPeriodMS", 100000);
        PlanYieldPolicyClassicTrialPeriod yieldPolicy(
            opCtx(), sort.get(), PlanYieldPolicy::YieldPolicy::YIELD_AUTO, nullptr);
        sort->attachNewYieldPolicy(&yieldPolicy);

        WorkingSetID id = WorkingSet::INVALID_ID;
        for (int i = 0; i < kDocuments - 1; ++i) {
            ASSERT_EQ(sort->work(&id), PlanStage::NEED_TIME);
        }
        ASSERT_EQ(sort->getCommonStats()->yields, 0);

        yieldPolicy.forceYield();
        ASSERT_EQ(sort->work(&id), PlanStage::NEED_TIME);
        ASSERT_EQ(sort->getCommonStats()->yields, 1);
        ASSERT_EQ(sort->work(&id), PlanStage::NEED_TIME);
        ASSERT_EQ(sort->work(&id), PlanStage::ADVANCED);
        ASSERT_EQ(ws.get(id)->doc.value().toBson()["a"].String(), "00001-heap-backed-input");
    }

    /**
     * Test function to verify sort stage. SortStageDefault will be initialized using 'patternStr',
     * 'collator', and 'limit;.
     *
     * 'inputStr' represents the input data set in a BSONObj.
     *     {input: [doc1, doc2, doc3, ...]}
     *
     * 'expectedStr; represents the expected sorted data set.
     *     {output: [docA, docB, docC, ...]}
     */
    void testWork(const char* patternStr,
                  CollatorInterface* collator,
                  int limit,
                  const char* inputStr,
                  const char* expectedStr) {
        // WorkingSet is not owned by stages
        // so it's fine to declare
        WorkingSet ws;

        auto expCtx = ExpressionContextBuilder{}
                          .opCtx(opCtx())
                          .collator(CollatorInterface::cloneCollator(collator))
                          .ns(kNss)
                          .build();
        // QueuedDataStage will be owned by SortStageDefault.
        auto queuedDataStage = std::make_unique<QueuedDataStage>(expCtx.get(), &ws);
        BSONObj inputObj = fromjson(inputStr);
        BSONElement inputElt = inputObj.getField("input");
        ASSERT(inputElt.isABSONObj());
        BSONObjIterator inputIt(inputElt.embeddedObject());
        while (inputIt.more()) {
            BSONElement elt = inputIt.next();
            ASSERT(elt.isABSONObj());
            BSONObj obj = elt.embeddedObject().getOwned();

            // Insert obj from input array into working set.
            WorkingSetID id = ws.allocate();
            WorkingSetMember* wsm = ws.get(id);
            wsm->doc = {SnapshotId(), Document{obj}};
            wsm->transitionToOwnedObj();
            queuedDataStage->pushBack(id);
        }

        auto sortPattern = fromjson(patternStr);

        auto sortKeyGen = std::make_unique<SortKeyGeneratorStage>(
            expCtx, std::move(queuedDataStage), &ws, sortPattern);

        SortStageDefault sort(expCtx,
                              &ws,
                              SortPattern{sortPattern, expCtx},
                              limit,
                              kMaxMemoryUsageBytes,
                              false,  // addSortKeyMetadata
                              std::move(sortKeyGen));

        WorkingSetID id = WorkingSet::INVALID_ID;
        PlanStage::StageState state = PlanStage::NEED_TIME;

        // Keep working sort stage until data is available.
        while (state == PlanStage::NEED_TIME) {
            state = sort.work(&id);
        }

        // QueuedDataStage's state should be EOF when sort is ready to advance.
        ASSERT_TRUE(sort.child()->child()->isEOF());

        // While there's data to be retrieved, state should be equal to ADVANCED.
        // Insert documents into BSON document in this format:
        //     {output: [docA, docB, docC, ...]}
        BSONObjBuilder bob;
        BSONArrayBuilder arr(bob.subarrayStart("output"));
        while (state == PlanStage::ADVANCED) {
            WorkingSetMember* member = ws.get(id);
            BSONObj obj = member->doc.value().toBson();
            arr.append(obj);
            state = sort.work(&id);
        }
        arr.doneFast();
        BSONObj outputObj = bob.obj();

        // Sort stage should be EOF after data is retrieved.
        ASSERT_EQUALS(state, PlanStage::IS_EOF);
        ASSERT_TRUE(sort.isEOF());

        // Finally, we get to compare the sorted results against what we expect.
        BSONObj expectedObj = fromjson(expectedStr);
        if (SimpleBSONObjComparator::kInstance.evaluate(outputObj != expectedObj)) {
            str::stream ss;
            // Even though we have the original string representation of the expected output,
            // we invoke BSONObj::toString() to get a format consistent with outputObj.
            ss << "Unexpected sort result with pattern=" << patternStr << "; limit=" << limit
               << ":\n"
               << "Expected: " << expectedObj.toString() << "\n"
               << "Actual:   " << outputObj.toString() << "\n";
            FAIL(std::string(ss));
        }
    }

private:
    ServiceContext::UniqueOperationContext _opCtx;
};

TEST_F(SortStageDefaultTest, SortEmptyWorkingSet) {
    WorkingSet ws;
    auto expCtx = ExpressionContextBuilder{}.opCtx(opCtx()).ns(kNss).build();
    // QueuedDataStage will be owned by SortStageDefault.
    auto queuedDataStage = std::make_unique<QueuedDataStage>(expCtx.get(), &ws);
    auto sortKeyGen =
        std::make_unique<SortKeyGeneratorStage>(expCtx, std::move(queuedDataStage), &ws, BSONObj());
    auto sortPattern = BSON("a" << 1);
    SortStageDefault sort(expCtx,
                          &ws,
                          SortPattern{sortPattern, expCtx},
                          0u,
                          kMaxMemoryUsageBytes,
                          false,  // addSortKeyMetadata
                          std::move(sortKeyGen));

    // Check initial EOF state.
    ASSERT_FALSE(sort.isEOF());

    // First call to work() sorts data in vector.
    WorkingSetID id = WorkingSet::INVALID_ID;
    auto state = sort.work(&id);
    ASSERT_EQUALS(state, PlanStage::NEED_TIME);

    // Finally we hit EOF.
    state = sort.work(&id);
    ASSERT_EQUALS(state, PlanStage::IS_EOF);

    ASSERT_TRUE(sort.isEOF());
}

TEST_F(SortStageDefaultTest, FullSortFinalizationIsInterruptible) {
    assertSortFinalizationIsInterruptible(0);
}

TEST_F(SortStageDefaultTest, TopKSortFinalizationIsInterruptible) {
    assertSortFinalizationIsInterruptible(8192);
}

TEST_F(SortStageDefaultTest, FinalizationUsesReattachedOperationContext) {
    assertSortFinalizationIsInterruptible(0, true, true);
}

TEST_F(SortStageDefaultTest, FullSortFinalizationChecksInterruptRepeatedly) {
    assertSortFinalizationIsInterruptible(0, false);
}

TEST_F(SortStageDefaultTest, TopKSortFinalizationChecksInterruptRepeatedly) {
    assertSortFinalizationIsInterruptible(8192, false);
}

TEST_F(SortStageDefaultTest, FullSortFinalizationYields) {
    assertSortYieldsDuringFinalization(16 * 1024 * 1024, false);
}

TEST_F(SortStageDefaultTest, SpillingSortYields) {
    assertSortYieldsDuringFinalization(64 * 1024, true);
}

TEST_F(SortStageDefaultTest, FinalizationDoesNotYieldInsideWriteUnitOfWork) {
    assertSortYieldsDuringFinalization(16 * 1024 * 1024, false, true);
}

TEST_F(SortStageDefaultTest, ForcedSpillDoesNotYieldWhileSaved) {
    WorkingSet ws;
    auto expCtx = ExpressionContextBuilder{}.opCtx(opCtx()).ns(kNss).allowDiskUse(true).build();
    unittest::TempDir tempDir("SortStageDefaultTest");
    expCtx->setTempDir(tempDir.path());
    auto input = std::make_unique<QueuedDataStage>(expCtx.get(), &ws);
    constexpr int kDocuments = 16384;
    for (int i = kDocuments; i > 0; --i) {
        auto id = ws.allocate();
        auto* member = ws.get(id);
        member->doc = {SnapshotId(), Document{{"a", i}}};
        member->transitionToOwnedObj();
        input->pushBack(id);
    }
    SortStageDefault sort(
        expCtx, &ws, SortPattern{BSON("a" << 1), expCtx}, 0, 64 * 1024, false, std::move(input));

    Lock::GlobalLock globalLock(opCtx(), MODE_IS);
    unittest::ServerParameterGuard yieldIterations("internalQueryExecYieldIterations", 1);
    PlanYieldPolicyClassicTrialPeriod yieldPolicy(
        opCtx(), &sort, PlanYieldPolicy::YieldPolicy::YIELD_AUTO, nullptr);
    sort.attachNewYieldPolicy(&yieldPolicy);

    WorkingSetID id = WorkingSet::INVALID_ID;
    for (int i = 0; i < kDocuments; ++i) {
        ASSERT_EQ(sort.work(&id), PlanStage::NEED_TIME);
    }

    const auto spilledRecordsBefore = sort.spilledKeyValuePairsForTest();
    sort.saveState();
    const auto yieldsAfterSave = sort.getCommonStats()->yields;
    sort.forceSpill(nullptr);
    ASSERT_EQ(sort.getCommonStats()->yields, yieldsAfterSave);
    ASSERT_GT(sort.spilledKeyValuePairsForTest(), spilledRecordsBefore);
    sort.restoreState({nullptr});

    // Finalization need not yield for this test; verify only that execution continues correctly.
    ASSERT_EQ(sort.work(&id), PlanStage::NEED_TIME);
    ASSERT_EQ(sort.work(&id), PlanStage::ADVANCED);
    ASSERT_EQ(ws.get(id)->doc.value().toBson()["a"].numberInt(), 1);
}

TEST_F(SortStageDefaultTest, LimitOneYieldOwnsActiveInputDefault) {
    assertLimitOneYieldOwnsActiveInput(false);
}

TEST_F(SortStageDefaultTest, LimitOneYieldOwnsActiveInputSimple) {
    assertLimitOneYieldOwnsActiveInput(true);
}

//
// Limit values
// The server interprets limit values from the user as follows:
//     0: no limit on query results. This is passed along unchanged to the sort stage.
//     >0: soft limit. Also unchanged in sort stage.
//     <0: hard limit. Absolute value is stored in parsed query and passed to sort stage.
// The sort stage treats both soft and hard limits in the same manner

//
// Sort without limit
// Implementation should keep all items fetched from child.
//

TEST_F(SortStageDefaultTest, SortAscending) {
    testWork("{a: 1}",
             nullptr,
             0,
             "{input: [{a: 2}, {a: 1}, {a: 3}]}",
             "{output: [{a: 1}, {a: 2}, {a: 3}]}");
}

TEST_F(SortStageDefaultTest, SortDescending) {
    testWork("{a: -1}",
             nullptr,
             0,
             "{input: [{a: 2}, {a: 1}, {a: 3}]}",
             "{output: [{a: 3}, {a: 2}, {a: 1}]}");
}

TEST_F(SortStageDefaultTest, SortIrrelevantSortKey) {
    testWork("{b: 1}",
             nullptr,
             0,
             "{input: [{a: 2}, {a: 1}, {a: 3}]}",
             "{output: [{a: 2}, {a: 1}, {a: 3}]}");
}

//
// Sorting with limit > 1
// Implementation should retain top N items
// and discard the rest.
//

TEST_F(SortStageDefaultTest, SortAscendingWithLimit) {
    testWork(
        "{a: 1}", nullptr, 2, "{input: [{a: 2}, {a: 1}, {a: 3}]}", "{output: [{a: 1}, {a: 2}]}");
}

TEST_F(SortStageDefaultTest, SortDescendingWithLimit) {
    testWork(
        "{a: -1}", nullptr, 2, "{input: [{a: 2}, {a: 1}, {a: 3}]}", "{output: [{a: 3}, {a: 2}]}");
}

//
// Sorting with limit > size of data set
// Implementation should retain top N items
// and discard the rest.
//

TEST_F(SortStageDefaultTest, SortAscendingWithLimitGreaterThanInputSize) {
    testWork("{a: 1}",
             nullptr,
             10,
             "{input: [{a: 2}, {a: 1}, {a: 3}]}",
             "{output: [{a: 1}, {a: 2}, {a: 3}]}");
}

TEST_F(SortStageDefaultTest, SortDescendingWithLimitGreaterThanInputSize) {
    testWork("{a: -1}",
             nullptr,
             10,
             "{input: [{a: 2}, {a: 1}, {a: 3}]}",
             "{output: [{a: 3}, {a: 2}, {a: 1}]}");
}

//
// Sorting with limit 1
// Implementation should optimize this into a running maximum.
//

TEST_F(SortStageDefaultTest, SortAscendingWithLimitOfOne) {
    testWork("{a: 1}", nullptr, 1, "{input: [{a: 2}, {a: 1}, {a: 3}]}", "{output: [{a: 1}]}");
}

TEST_F(SortStageDefaultTest, SortDescendingWithLimitOfOne) {
    testWork("{a: -1}", nullptr, 1, "{input: [{a: 2}, {a: 1}, {a: 3}]}", "{output: [{a: 3}]}");
}

TEST_F(SortStageDefaultTest, SortAscendingWithCollation) {
    CollatorInterfaceMock collator(CollatorInterfaceMock::MockType::kReverseString);
    testWork("{a: 1}",
             &collator,
             0,
             "{input: [{a: 'ba'}, {a: 'aa'}, {a: 'ab'}]}",
             "{output: [{a: 'aa'}, {a: 'ba'}, {a: 'ab'}]}");
}

TEST_F(SortStageDefaultTest, SortDescendingWithCollation) {
    CollatorInterfaceMock collator(CollatorInterfaceMock::MockType::kReverseString);
    testWork("{a: -1}",
             &collator,
             0,
             "{input: [{a: 'ba'}, {a: 'aa'}, {a: 'ab'}]}",
             "{output: [{a: 'ab'}, {a: 'ba'}, {a: 'aa'}]}");
}
}  // namespace
