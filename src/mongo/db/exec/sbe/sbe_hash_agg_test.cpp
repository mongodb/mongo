// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

/**
 * This file contains tests for sbe::HashAggStage.
 */

#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/curop.h"
#include "mongo/db/exec/sbe/expressions/compile_ctx.h"
#include "mongo/db/exec/sbe/expressions/expression.h"
#include "mongo/db/exec/sbe/expressions/sbe_fn_names.h"
#include "mongo/db/exec/sbe/sbe_plan_stage_test.h"
#include "mongo/db/exec/sbe/sbe_unittest_assert.h"
#include "mongo/db/exec/sbe/stages/hash_agg.h"
#include "mongo/db/exec/sbe/stages/hash_agg_accumulator.h"
#include "mongo/db/exec/sbe/stages/plan_stats.h"
#include "mongo/db/exec/sbe/stages/project.h"
#include "mongo/db/exec/sbe/stages/stages.h"
#include "mongo/db/exec/sbe/values/slot.h"
#include "mongo/db/exec/sbe/values/value.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/query/collation/collator_interface.h"
#include "mongo/db/query/collation/collator_interface_mock.h"
#include "mongo/db/query/compiler/physical_model/query_solution/stage_types.h"
#include "mongo/db/query/stage_builder/sbe/gen_helpers.h"
#include "mongo/db/record_id.h"
#include "mongo/db/shard_role/lock_manager/d_concurrency.h"
#include "mongo/db/shard_role/lock_manager/lock_manager_defs.h"
#include "mongo/stdx/unordered_map.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/tick_source_mock.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include <boost/optional/optional.hpp>

namespace mongo::sbe {
class HashAggStageTest : public PlanStageTestFixture {
public:
    using PlanStageTestFixture::PlanStageTestFixture;

    std::pair<value::SlotId, std::unique_ptr<PlanStage>> makeCountHashAgg(
        std::unique_ptr<PlanStage> scanStage,
        value::SlotId scanSlot,
        PlanYieldPolicySBE* yieldPolicy = nullptr) {
        auto countsSlot = generateSlotId();
        auto spillSlot = generateSlotId();
        auto stage = makeS<HashAggStage>(
            std::move(scanStage),
            makeSV(scanSlot),
            makeSV(generateSlotId()),
            makeHashAggAccumulatorList(std::make_unique<CompiledHashAggAccumulator>(
                countsSlot,
                spillSlot,
                makeFunction(
                    EFn::kSum,
                    makeE<EConstant>(value::TypeTags::NumberInt64, value::bitcastFrom<int64_t>(1))),
                makeFunction(EFn::kSum, makeVariable(spillSlot)))),
            true,
            boost::none,
            true /* allowDiskUse */,
            yieldPolicy,
            kEmptyPlanNodeId);
        return {countsSlot, std::move(stage)};
    }

    void setUp() override {
        PlanStageTestFixture::setUp();
        _globalLock = std::make_unique<Lock::GlobalLock>(operationContext(), MODE_IS);
    }

    void tearDown() override {
        _globalLock.reset();
        PlanStageTestFixture::tearDown();
    }

    void performHashAggWithSpillChecking(
        BSONArray inputArr,
        BSONArray expectedOutputArray,
        bool shouldSpill = false,
        std::unique_ptr<mongo::CollatorInterfaceMock> optionalCollator = nullptr);

    void runAndAssertForceSpill(mongo::sbe::PlanStage* stage,
                                const SpillingStats& expectedSpillingStats) {
        // Get ready to yield.
        stage->saveState();

        // Force spill.
        stage->forceSpill(/*yieldPolicy=*/nullptr);

        // Check stats to make sure it spilled
        auto stats = static_cast<const HashAggStats*>(stage->getSpecificStats());
        ASSERT_TRUE(stats->usedDisk);
        ASSERT_EQ(expectedSpillingStats.getSpills(), stats->spillingStats.getSpills());
        ASSERT_EQ(expectedSpillingStats.getSpilledRecords(),
                  stats->spillingStats.getSpilledRecords());

        ASSERT_EQ(stage->getMemoryTracker()->inUseTrackedMemoryBytes(), 0);

        // Get ready to retrieve more records.
        stage->restoreState();
    }

    void checkMemoryStats(mongo::sbe::PlanStage* stage, bool spill) {
        ASSERT_GT(stage->getMemoryTracker()->peakTrackedMemoryBytes(), 0);
        if (spill) {
            ASSERT_EQ(stage->getMemoryTracker()->inUseTrackedMemoryBytes(), 0);
        } else {
            ASSERT_GT(stage->getMemoryTracker()->inUseTrackedMemoryBytes(), 0);
        }
        auto stats = static_cast<const HashAggStats*>(stage->getSpecificStats());
        ASSERT_GT(stats->peakTrackedMemBytes, 0);
    }

    // Returns the (inUse, peak) memory-tracking stats currently recorded in this operation's CurOp.
    // The SBE HashAggStage's memory tracker reports these values to CurOp via the operation-wide
    // memory tracker.
    std::pair<int64_t, int64_t> getCurOpMemoryStats() {
        CurOp* curOp = CurOp::get(operationContext());
        return {curOp->getInUseTrackedMemoryBytes(), curOp->getPeakTrackedMemoryBytes()};
    }

    // Bundle that keeps a prepared-and-run HashAggStage (plus everything it depends on) alive so a
    // caller can inspect memory-tracking state before the stage is destroyed.
    struct RunResult {
        std::unique_ptr<CompileCtx> ctx;
        std::unique_ptr<PlanStage> stage;
        value::TagValueOwned results;
    };

    // Builds a simple $group-style HashAggStage that groups a small integer input by value and sums
    // a constant per document, runs it to completion, and returns the still-open stage so the
    // caller can inspect its memory tracker and the CurOp stats.
    RunResult runGroupingSumHashAgg() {
        BSONArrayBuilder bab;
        for (int i = 0; i < 100; ++i) {
            bab.append(i % 10);
        }
        value::TagValueOwned inputOwned =
            value::TagValueOwned::fromRaw(stage_builder::makeValue(bab.arr()));

        auto makeStageFn = [this](value::SlotId scanSlot, std::unique_ptr<PlanStage> scanStage) {
            auto countsSlot = generateSlotId();
            auto spillSlot = generateSlotId();
            auto hashAggStage = makeS<HashAggStage>(
                std::move(scanStage),
                makeSV(scanSlot),
                makeSV(generateSlotId()),
                makeHashAggAccumulatorList(std::make_unique<CompiledHashAggAccumulator>(
                    countsSlot,
                    spillSlot,
                    makeFunction(EFn::kSum,
                                 makeE<EConstant>(value::TypeTags::NumberInt64,
                                                  value::bitcastFrom<int64_t>(1))),
                    makeFunction(EFn::kSum, makeVariable(spillSlot)))),
                true,
                boost::none,
                /*allowDiskUse=*/false,
                /*yieldPolicy=*/nullptr,
                kEmptyPlanNodeId);
            return std::make_pair(countsSlot, std::move(hashAggStage));
        };

        auto ctx = makeCompileCtx();
        auto [scanSlot, scanStage] = generateVirtualScan(std::move(inputOwned));
        auto [outputSlot, stage] = makeStageFn(scanSlot, std::move(scanStage));
        auto resultAccessor = prepareTree(ctx.get(), stage.get(), outputSlot);
        value::TagValueOwned results =
            value::TagValueOwned::fromRaw(getAllResults(stage.get(), resultAccessor));
        return {std::move(ctx), std::move(stage), std::move(results)};
    }

private:
    std::unique_ptr<Lock::GlobalLock> _globalLock;
};

void HashAggStageTest::performHashAggWithSpillChecking(
    BSONArray inputArr,
    BSONArray expectedOutputArray,
    bool shouldSpill,
    std::unique_ptr<mongo::CollatorInterfaceMock> optionalCollator) {
    using namespace std::literals;

    auto [inputTag, inputVal] = stage_builder::makeValue(inputArr);
    value::TagValueOwned inputOwned = value::TagValueOwned::fromRaw(inputTag, inputVal);

    value::TagValueOwned expectedOwned =
        value::TagValueOwned::fromRaw(stage_builder::makeValue(expectedOutputArray));

    auto collatorSlot = generateSlotId();
    auto shouldUseCollator = optionalCollator != nullptr;

    auto makeStageFn = [this, collatorSlot, shouldUseCollator, shouldSpill](
                           value::SlotId scanSlot, std::unique_ptr<PlanStage> scanStage) {
        auto countsSlot = generateSlotId();
        auto spillSlot = generateSlotId();

        auto hashAggStage = makeS<HashAggStage>(
            std::move(scanStage),
            makeSV(scanSlot),
            makeSV(generateSlotId()),
            makeHashAggAccumulatorList(std::make_unique<CompiledHashAggAccumulator>(
                countsSlot,
                spillSlot,
                makeFunction(
                    EFn::kSum,
                    makeE<EConstant>(value::TypeTags::NumberInt64, value::bitcastFrom<int64_t>(1))),
                makeFunction(EFn::kSum, makeVariable(spillSlot)))),
            true,
            boost::optional<value::SlotId>{shouldUseCollator, collatorSlot},
            shouldSpill,
            /*yieldPolicy=*/nullptr,
            kEmptyPlanNodeId);

        return std::make_pair(countsSlot, std::move(hashAggStage));
    };

    auto ctx = makeCompileCtx();

    value::OwnedValueAccessor collatorAccessor;
    if (shouldUseCollator) {
        ctx->pushCorrelated(collatorSlot, &collatorAccessor);
        collatorAccessor.reset(value::TypeTags::collator,
                               value::bitcastFrom<CollatorInterface*>(optionalCollator.release()));
    }

    // Generate a mock scan from 'input' with a single output slot.
    auto [scanSlot, scanStage] = generateVirtualScan(std::move(inputOwned));

    auto [outputSlot, stage] = makeStageFn(scanSlot, std::move(scanStage));
    auto resultAccessor = prepareTree(ctx.get(), stage.get(), outputSlot);

    // Get all the results produced.
    value::TagValueOwned resultsOwned =
        value::TagValueOwned::fromRaw(getAllResults(stage.get(), resultAccessor));

    // Sort results for stable compare, since the counts could come out in any order.
    std::vector<value::TagValueView> resultsContents;
    auto resultsView = value::getArrayView(resultsOwned.value());
    for (size_t i = 0; i < resultsView->size(); i++) {
        resultsContents.push_back(resultsView->getAt(i));
    }

    // Sort 'resultContents' in descending order.
    std::sort(resultsContents.begin(),
              resultsContents.end(),
              [](const value::TagValueView lhs, const value::TagValueView rhs) -> bool {
                  auto [lhsTag, lhsVal] = lhs;
                  auto [rhsTag, rhsVal] = rhs;
                  auto [compareTag, compareVal] =
                      value::compareValue(lhsTag, lhsVal, rhsTag, rhsVal);
                  ASSERT_EQ(compareTag, value::TypeTags::NumberInt32);
                  return value::bitcastTo<int32_t>(compareVal) > 0;
              });

    value::TagValueOwned sortedResultsOwned = value::TagValueOwned::fromRaw(value::makeNewArray());
    auto sortedResultsView = value::getArrayView(sortedResultsOwned.value());
    for (auto [tag, val] : resultsContents) {
        auto [tagCopy, valCopy] = copyValue(tag, val);
        sortedResultsView->push_back_raw(tagCopy, valCopy);
    }

    ASSERT_SBE_VALUE_EQ(sortedResultsOwned.tag(),
                        sortedResultsOwned.value(),
                        expectedOwned.tag(),
                        expectedOwned.value());
    ASSERT_GT(stage->getMemoryTracker()->peakTrackedMemoryBytes(), 0);
    if (shouldSpill) {
        ASSERT_EQ(stage->getMemoryTracker()->inUseTrackedMemoryBytes(), 0);
    } else {
        ASSERT_GT(stage->getMemoryTracker()->inUseTrackedMemoryBytes(), 0);
    }
};

namespace {
/**
 * Extended type ops whose makeCopy() always throws a DBException (which is not std::bad_alloc).
 * Used to force value::copyValue() to throw while a hashed container is being mutated.
 */
struct ThrowingCopyTypeOps {
    static std::pair<value::TypeTags, value::Value> makeCopy(value::Value) {
        uasserted(13955301, "simulated copyValue() failure");
    }

    static void release(value::Value) {}

    static std::string print(value::Value) {
        return "ThrowingCopy";
    }

    static size_t getApproxSize(value::Value) {
        return 0;
    }

    static constexpr value::ExtendedTypeOps typeOps{&makeCopy, &release, &print, &getApproxSize};
};

/**
 * RAII helper that installs custom extended type ops for a tag and restores the previously
 * registered ops on destruction.
 */
class ScopedExtendedTypeOpsOverride {
public:
    ScopedExtendedTypeOpsOverride(value::TypeTags tag, const value::ExtendedTypeOps* ops)
        : _tag(tag), _previousOps(value::getExtendedTypeOps(tag)) {
        value::registerExtendedTypeOps(tag, ops);
    }

    ~ScopedExtendedTypeOpsOverride() {
        value::registerExtendedTypeOps(_tag, _previousOps);
    }

    ScopedExtendedTypeOpsOverride(const ScopedExtendedTypeOpsOverride&) = delete;
    ScopedExtendedTypeOpsOverride& operator=(const ScopedExtendedTypeOpsOverride&) = delete;

private:
    const value::TypeTags _tag;
    const value::ExtendedTypeOps* const _previousOps;
};
}  // namespace

TEST_F(HashAggStageTest, OpenIsExceptionSafeWhenGroupByKeyCopyThrows) {
    // Force value::copyValue() to throw a DBException (not std::bad_alloc) for pcreRegex values.
    ScopedExtendedTypeOpsOverride overrideOps(value::TypeTags::pcreRegex,
                                              &ThrowingCopyTypeOps::typeOps);

    // The child yields a single row; a project maps the group-by slot to a pcreRegex constant
    // whose deep copy throws.
    auto [inputTag, inputVal] = value::makeNewArray();
    value::getArrayView(inputVal)->push_back_raw(value::TypeTags::NumberInt32,
                                                 value::bitcastFrom<int32_t>(1));
    value::TagValueOwned inputOwned = value::TagValueOwned::fromRaw(inputTag, inputVal);

    auto ctx = makeCompileCtx();
    auto [scanSlot, scanStage] = generateVirtualScan(std::move(inputOwned));

    auto groupBySlot = generateSlotId();
    auto projStage =
        makeProjectStage(std::move(scanStage),
                         kEmptyPlanNodeId,
                         groupBySlot,
                         makeE<EConstant>(value::TypeTags::pcreRegex,
                                          value::bitcastFrom<char*>(reinterpret_cast<char*>(0x1))));

    auto countsSlot = generateSlotId();
    auto spillSlot = generateSlotId();
    auto stage =
        makeS<HashAggStage>(std::move(projStage),
                            makeSV(groupBySlot),
                            makeSV(generateSlotId()),
                            makeHashAggAccumulatorList(std::make_unique<CompiledHashAggAccumulator>(
                                countsSlot,
                                spillSlot,
                                makeFunction(EFn::kSum,
                                             makeE<EConstant>(value::TypeTags::NumberInt64,
                                                              value::bitcastFrom<int64_t>(1))),
                                makeFunction(EFn::kSum, makeVariable(spillSlot)))),
                            true,
                            boost::none,
                            /*allowDiskUse=*/true,
                            /*yieldPolicy=*/nullptr,
                            kEmptyPlanNodeId);

    // prepareTree() calls open(), which throws when it tries to copy the group-by key.
    ASSERT_THROWS_CODE(prepareTree(ctx.get(), stage.get(), countsSlot), DBException, 13955301);
}

// The SBE HashAggStage's operation memory tracker only pushes memory-usage updates to CurOp when
// usage crosses a chunk boundary. With a chunk size larger than anything this small aggregation
// consumes, the tracker never crosses a boundary, so nothing is reported to CurOp while the stage
// still holds its memory, even though the stage-local tracker reflects the exact usage.
TEST_F(HashAggStageTest, MemoryTrackerDefersCurOpReportingBelowChunkBoundary) {
    unittest::ServerParameterGuard featureFlag("featureFlagQueryMemoryTracking", true);
    unittest::ServerParameterGuard chunkSize("internalQueryMaxWriteToCurOpMemoryUsageBytes",
                                             100 * 1024 * 1024);

    auto run = runGroupingSumHashAgg();

    // The stage-local tracker reflects exact, non-zero usage that is still being held.
    ASSERT_GT(run.stage->getMemoryTracker()->inUseTrackedMemoryBytes(), 0);
    ASSERT_GT(run.stage->getMemoryTracker()->peakTrackedMemoryBytes(), 0);

    // But because usage never crossed the (large) chunk boundary, CurOp was never updated.
    auto [curOpInUse, curOpPeak] = getCurOpMemoryStats();
    ASSERT_EQ(curOpInUse, 0);
    ASSERT_EQ(curOpPeak, 0);
}

// With a chunk size of 1 byte the tracker reports on essentially every add(), so CurOp ends up
// mirroring the stage-local tracker's usage. This confirms that the SBE HashAggStage's tracker
// actually consults the chunk-size knob.
TEST_F(HashAggStageTest, MemoryTrackerReportsToCurOpWhenChunkBoundaryCrossed) {
    unittest::ServerParameterGuard featureFlag("featureFlagQueryMemoryTracking", true);
    unittest::ServerParameterGuard chunkSize("internalQueryMaxWriteToCurOpMemoryUsageBytes", 1);

    auto run = runGroupingSumHashAgg();

    auto stageInUse = run.stage->getMemoryTracker()->inUseTrackedMemoryBytes();
    auto stagePeak = run.stage->getMemoryTracker()->peakTrackedMemoryBytes();
    ASSERT_GT(stageInUse, 0);

    auto [curOpInUse, curOpPeak] = getCurOpMemoryStats();
    ASSERT_EQ(curOpInUse, stageInUse);
    ASSERT_EQ(curOpPeak, stagePeak);
}

TEST_F(HashAggStageTest, HashAggMinMaxTest) {
    using namespace std::literals;

    BSONArrayBuilder bab1;
    bab1.append("D").append("a").append("F").append("e").append("B").append("c");
    auto [inputTag, inputVal] = stage_builder::makeValue(bab1.arr());
    value::TagValueOwned inputOwned = value::TagValueOwned::fromRaw(inputTag, inputVal);

    BSONArrayBuilder bab2;
    bab2.append("B").append("e").append("a").append("F");
    auto [expectedTag, expectedVal] = stage_builder::makeValue(BSON_ARRAY(bab2.arr()));
    value::TagValueOwned expectedOwned = value::TagValueOwned::fromRaw(expectedTag, expectedVal);

    auto collator =
        std::make_unique<CollatorInterfaceMock>(CollatorInterfaceMock::MockType::kToLowerString);

    auto makeStageFn = [this, &collator](value::SlotId scanSlot,
                                         std::unique_ptr<PlanStage> scanStage) {
        auto collExpr = makeE<EConstant>(
            value::TypeTags::collator, value::bitcastFrom<CollatorInterface*>(collator.release()));

        // Build a HashAggStage that exercises the collMin() and collMax() aggregate functions.
        auto minSlot = generateSlotId();
        auto maxSlot = generateSlotId();
        auto collMinSlot = generateSlotId();
        auto collMaxSlot = generateSlotId();
        auto hashAggStage = makeS<HashAggStage>(
            std::move(scanStage),
            makeSV(),
            makeSV(),
            makeHashAggAccumulatorList(
                std::make_unique<CompiledHashAggAccumulator>(
                    minSlot,
                    generateSlotId(),
                    makeFunction(EFn::kMin, makeE<EVariable>(scanSlot)),
                    makeFunction(EFn::kFail,
                                 makeInt32Constant(ErrorCodes::NotImplemented),
                                 makeStringConstant("Unexpected merge with allowDiskUse=false"))),
                std::make_unique<CompiledHashAggAccumulator>(
                    maxSlot,
                    generateSlotId(),
                    makeFunction(EFn::kMax, makeE<EVariable>(scanSlot)),
                    makeFunction(EFn::kFail,
                                 makeInt32Constant(ErrorCodes::NotImplemented),
                                 makeStringConstant("Unexpected merge with allowDiskUse=false"))),
                std::make_unique<CompiledHashAggAccumulator>(
                    collMinSlot,
                    generateSlotId(),
                    makeFunction(EFn::kCollMin, collExpr->clone(), makeE<EVariable>(scanSlot)),
                    makeFunction(EFn::kFail,
                                 makeInt32Constant(ErrorCodes::NotImplemented),
                                 makeStringConstant("Unexpected merge with allowDiskUse=false"))),
                std::make_unique<CompiledHashAggAccumulator>(
                    collMaxSlot,
                    generateSlotId(),
                    makeFunction(EFn::kCollMax, collExpr->clone(), makeE<EVariable>(scanSlot)),
                    makeFunction(EFn::kFail,
                                 makeInt32Constant(ErrorCodes::NotImplemented),
                                 makeStringConstant("Unexpected merge with allowDiskUse=false")))),
            true,
            boost::none,
            /*allowDiskUse=*/false,
            /*yieldPolicy=*/nullptr,
            kEmptyPlanNodeId);

        auto outSlot = generateSlotId();
        auto projectStage = makeProjectStage(std::move(hashAggStage),
                                             kEmptyPlanNodeId,
                                             outSlot,
                                             makeFunction(EFn::kNewArray,
                                                          makeE<EVariable>(minSlot),
                                                          makeE<EVariable>(maxSlot),
                                                          makeE<EVariable>(collMinSlot),
                                                          makeE<EVariable>(collMaxSlot)));

        return std::make_pair(outSlot, std::move(projectStage));
    };

    inputOwned.reset();
    expectedOwned.reset();
    runTest(inputTag, inputVal, expectedTag, expectedVal, makeStageFn);
}

TEST_F(HashAggStageTest, HashAggAddToSetTest) {
    using namespace std::literals;

    BSONArrayBuilder bab;
    bab.append("cc").append("BB").append("Aa").append("Bb").append("dD").append("aA");
    bab.append("CC").append("AA").append("Dd").append("cC").append("bb").append("DD");
    auto [inputTag, inputVal] = stage_builder::makeValue(bab.arr());
    value::TagValueOwned inputOwned = value::TagValueOwned::fromRaw(inputTag, inputVal);

    value::TagValueOwned expectedOwned = value::TagValueOwned::fromRaw(value::makeNewArray());
    for (auto&& sv : std::array<std::string_view, 4>{"Aa", "BB", "cc", "dD"}) {
        auto [tag, val] = value::makeNewString(sv);
        value::getArrayView(expectedOwned.value())->push_back_raw(tag, val);
    }

    auto collator =
        std::make_unique<CollatorInterfaceMock>(CollatorInterfaceMock::MockType::kToLowerString);

    auto makeStageFn = [this, &collator](value::SlotId scanSlot,
                                         std::unique_ptr<PlanStage> scanStage) {
        auto collExpr = makeE<EConstant>(
            value::TypeTags::collator, value::bitcastFrom<CollatorInterface*>(collator.release()));

        // Build a HashAggStage that exercises the collAddToSet() aggregate function.
        auto hashAggSlot = generateSlotId();
        auto hashAggStage = makeS<HashAggStage>(
            std::move(scanStage),
            makeSV(),
            makeSV(),
            makeHashAggAccumulatorList(std::make_unique<CompiledHashAggAccumulator>(
                hashAggSlot,
                generateSlotId(),
                makeFunction(EFn::kCollAddToSet, std::move(collExpr), makeE<EVariable>(scanSlot)),
                makeFunction(EFn::kFail,
                             makeInt32Constant(ErrorCodes::NotImplemented),
                             makeStringConstant("Unexpected merge with allowDiskUse=false")))),
            true,
            boost::none,
            /*allowDiskUse=*/false,
            /*yieldPolicy=*/nullptr,
            kEmptyPlanNodeId);

        return std::make_pair(hashAggSlot, std::move(hashAggStage));
    };

    // Generate a mock scan from 'input' with a single output slot.
    auto [scanSlot, scanStage] = generateVirtualScan(std::move(inputOwned));

    // Call the 'makeStage' callback to create the PlanStage that we want to test, passing in
    // the mock scan subtree and its output slot.
    auto [outputSlot, stage] = makeStageFn(scanSlot, std::move(scanStage));

    // Prepare the tree and get the SlotAccessor for the output slot.
    auto ctx = makeCompileCtx();
    auto resultAccessor = prepareTree(ctx.get(), stage.get(), outputSlot);

    // Get all the results produced by the PlanStage we want to test.
    value::TagValueOwned resultsOwned =
        value::TagValueOwned::fromRaw(getAllResults(stage.get(), resultAccessor));

    // Retrieve the first element from the results array.
    value::ArrayEnumerator resultsEnumerator{resultsOwned.tag(), resultsOwned.value()};
    ASSERT_TRUE(!resultsEnumerator.atEnd());
    auto [elemTag, elemVal] = resultsEnumerator.getViewOfValue();

    // Convert the element into an InternalHashSet 'as' (with no collation).
    value::TagValueOwned asOwned =
        value::TagValueOwned::fromRaw(value::arrayToSet(elemTag, elemVal));
    ASSERT_TRUE(asOwned.tag() == value::TypeTags::InternalHashSet);

    // Assert that 'as' and 'expected' are the same size and contain the same values.
    auto as = value::getInternalHashSetView(asOwned.value());
    size_t expectedSize = 0;
    value::ArrayEnumerator expectedEnumerator{expectedOwned.tag(), expectedOwned.value()};

    for (; !expectedEnumerator.atEnd(); expectedEnumerator.advance()) {
        ASSERT_TRUE(as->values().count(expectedEnumerator.getViewOfValue()));
        ++expectedSize;
    }

    ASSERT_TRUE(as->size() == expectedSize);

    // Assert that the results array does not contain more than one element.
    resultsEnumerator.advance();
    ASSERT_TRUE(resultsEnumerator.atEnd());

    // The group-by key is empty, so we never compute an estimate for the amount of memory.
    ASSERT_EQ(stage->getMemoryTracker()->peakTrackedMemoryBytes(), 0);
    ASSERT_EQ(stage->getMemoryTracker()->inUseTrackedMemoryBytes(), 0);
}

TEST_F(HashAggStageTest, HashAggCollationTest) {
    auto inputArr = BSON_ARRAY("A" << "a"
                                   << "b"
                                   << "c"
                                   << "B"
                                   << "a");

    // Collator groups the values as: ["A", "a", "a"], ["B", "b"], ["c"].
    auto collatorExpectedOutputArr = BSON_ARRAY(3 << 2 << 1);
    auto lowerStringCollator =
        std::make_unique<CollatorInterfaceMock>(CollatorInterfaceMock::MockType::kToLowerString);
    performHashAggWithSpillChecking(
        inputArr, collatorExpectedOutputArr, false, std::move(lowerStringCollator));

    // No Collator groups the values as: ["a", "a"], ["A"], ["B"], ["b"], ["c"].
    auto nonCollatorExpectedOutputArr = BSON_ARRAY(2 << 1 << 1 << 1 << 1);
    performHashAggWithSpillChecking(inputArr, nonCollatorExpectedOutputArr);
}

using HashAggStageDeathTest = HashAggStageTest;

DEATH_TEST_REGEX_F(HashAggStageDeathTest,
                   GroupByOutputSlotsMustMatchGroupBySlots,
                   "Tripwire assertion.*13871410") {
    auto [scanSlot, scanStage] = generateVirtualScan(
        value::TagValueOwned::fromRaw(stage_builder::makeValue(BSON_ARRAY(1 << 2))));
    makeS<HashAggStage>(std::move(scanStage),
                        makeSV(scanSlot),
                        makeSV(),
                        makeHashAggAccumulatorList(),
                        true,
                        boost::none,
                        /*allowDiskUse=*/false,
                        /*yieldPolicy=*/nullptr,
                        kEmptyPlanNodeId);
}

DEATH_TEST_REGEX_F(HashAggStageDeathTest,
                   GroupByOutputSlotsMustNotRepeat,
                   "Tripwire assertion.*7039551") {
    auto [scanSlots, scanStage] =
        generateVirtualScanMulti(2,
                                 value::TagValueOwned::fromRaw(stage_builder::makeValue(
                                     BSON_ARRAY(BSON_ARRAY(1 << 2) << BSON_ARRAY(3 << 4)))));
    auto outSlot = generateSlotId();
    auto stage = makeS<HashAggStage>(std::move(scanStage),
                                     scanSlots,
                                     makeSV(outSlot, outSlot),
                                     makeHashAggAccumulatorList(),
                                     true,
                                     boost::none,
                                     /*allowDiskUse=*/false,
                                     /*yieldPolicy=*/nullptr,
                                     kEmptyPlanNodeId);
    auto ctx = makeCompileCtx();
    prepareTree(ctx.get(), stage.get(), outSlot);
}

TEST_F(HashAggStageTest, HashAggBasicCountNoSpill) {
    // We shouldn't spill to disk if memory is plentiful (which by default it is), even if we are
    // allowed to.

    auto ctx = makeCompileCtx();

    // Build a scan of the [5,6,7,5,6,7,6,7,7] input array.
    auto [inputTag, inputVal] =
        stage_builder::makeValue(BSON_ARRAY(5 << 6 << 7 << 5 << 6 << 7 << 6 << 7 << 7));
    auto [scanSlot, scanStage] =
        generateVirtualScan(value::TagValueMaybeOwned::fromRaw(true, inputTag, inputVal));

    // Build a HashAggStage, group by the scanSlot and compute a simple count.
    auto countsSlot = generateSlotId();
    auto spillSlot = generateSlotId();
    auto stage =
        makeS<HashAggStage>(std::move(scanStage),
                            makeSV(scanSlot),
                            makeSV(generateSlotId()),
                            makeHashAggAccumulatorList(std::make_unique<CompiledHashAggAccumulator>(
                                countsSlot,
                                spillSlot,
                                makeFunction(EFn::kSum,
                                             makeE<EConstant>(value::TypeTags::NumberInt64,
                                                              value::bitcastFrom<int64_t>(1))),
                                makeFunction(EFn::kSum, makeVariable(spillSlot)))),
                            true,
                            boost::none,
                            /*allowDiskUse=*/true,
                            /*yieldPolicy=*/nullptr,
                            kEmptyPlanNodeId);

    // Prepare the tree and get the 'SlotAccessor' for the output slot.
    auto resultAccessor = prepareTree(ctx.get(), stage.get(), countsSlot);

    // Read in all of the results.
    std::set<int64_t> results;
    while (stage->getNext() == PlanState::ADVANCED) {
        auto [resTag, resVal] = resultAccessor->getViewOfValue();
        ASSERT_EQ(value::TypeTags::NumberInt64, resTag);
        ASSERT_TRUE(results.insert(value::bitcastFrom<int64_t>(resVal)).second);
    }

    // Check that the results match the expected.
    ASSERT_EQ(3, results.size());
    ASSERT_EQ(1, results.count(2));  // 2 of "5"s
    ASSERT_EQ(1, results.count(3));  // 3 of "6"s
    ASSERT_EQ(1, results.count(4));  // 4 of "7"s

    // Check that the spilling behavior matches the expected.
    auto stats = static_cast<const HashAggStats*>(stage->getSpecificStats());
    ASSERT_FALSE(stats->usedDisk);
    ASSERT_EQ(0, stats->spillingStats.getSpills());
    ASSERT_EQ(0, stats->spillingStats.getSpilledRecords());

    checkMemoryStats(stage.get(), /*spill=*/false);
    stage->close();
}

TEST_F(HashAggStageTest, HashAggBasicCountForceSpill) {
    auto ctx = makeCompileCtx();

    // Build a scan of the [5,6,7,5,6,7,6,7,7] input array.
    auto [inputTag, inputVal] =
        stage_builder::makeValue(BSON_ARRAY(5 << 6 << 7 << 5 << 6 << 7 << 6 << 7 << 7));
    auto [scanSlot, scanStage] =
        generateVirtualScan(value::TagValueMaybeOwned::fromRaw(true, inputTag, inputVal));

    // Build a HashAggStage, group by the scanSlot and compute a simple count.
    auto countsSlot = generateSlotId();
    auto spillSlot = generateSlotId();
    auto stage =
        makeS<HashAggStage>(std::move(scanStage),
                            makeSV(scanSlot),
                            makeSV(generateSlotId()),
                            makeHashAggAccumulatorList(std::make_unique<CompiledHashAggAccumulator>(
                                countsSlot,
                                spillSlot,
                                makeFunction(EFn::kSum,
                                             makeE<EConstant>(value::TypeTags::NumberInt64,
                                                              value::bitcastFrom<int64_t>(1))),
                                makeFunction(EFn::kSum, makeVariable(spillSlot)))),
                            true,
                            boost::none,
                            /*allowDiskUse=*/true,
                            /*yieldPolicy=*/nullptr,
                            kEmptyPlanNodeId);

    // Prepare the tree and get the 'SlotAccessor' for the output slot.
    auto resultAccessor = prepareTree(ctx.get(), stage.get(), countsSlot);

    // Read in all of the results.
    std::set<int64_t> results;
    bool firstForceSpill = true;
    bool secondForceSpill = true;
    while (stage->getNext() == PlanState::ADVANCED) {
        auto [resTag, resVal] = resultAccessor->getViewOfValue();
        ASSERT_EQ(value::TypeTags::NumberInt64, resTag);
        ASSERT_TRUE(results.insert(value::bitcastFrom<int64_t>(resVal)).second);
        if (firstForceSpill) {
            // Make sure it has not spilled already.
            auto stats = static_cast<const HashAggStats*>(stage->getSpecificStats());
            ASSERT_FALSE(stats->usedDisk);
            ASSERT_EQ(0, stats->spillingStats.getSpills());
            ASSERT_EQ(0, stats->spillingStats.getSpilledRecords());

            SpillingStats expectedSpillingStats;
            expectedSpillingStats.incrementSpills();
            // There are three records in total and one has been already consumed.
            expectedSpillingStats.incrementSpilledRecords(2);
            runAndAssertForceSpill(stage.get(), expectedSpillingStats);

            firstForceSpill = false;
        } else if (secondForceSpill) {
            auto statsBeforeForceSpill =
                static_cast<const HashAggStats*>(stage->getSpecificStats());
            runAndAssertForceSpill(stage.get(), statsBeforeForceSpill->spillingStats);
            secondForceSpill = false;
        }
    }

    // Check that the results match the expected.
    ASSERT_EQ(3, results.size());
    ASSERT_EQ(1, results.count(2));  // 2 of "5"s
    ASSERT_EQ(1, results.count(3));  // 3 of "6"s
    ASSERT_EQ(1, results.count(4));  // 4 of "7"s

    // Check that the spilling behavior matches the expected.
    auto stats = static_cast<const HashAggStats*>(stage->getSpecificStats());
    ASSERT_TRUE(stats->usedDisk);
    ASSERT_EQ(1, stats->spillingStats.getSpills());
    ASSERT_EQ(2, stats->spillingStats.getSpilledRecords());

    checkMemoryStats(stage.get(), /*spill=*/true);
    stage->close();
}

TEST_F(HashAggStageTest, HashAggBasicCountSpill) {
    // We estimate the size of result row like {int64, int64} at 50B. Set the memory threshold to
    // 64B so that exactly one row fits in memory.
    unittest::ServerParameterGuard maxMemoryLimit(
        "internalQuerySlotBasedExecutionHashAggApproxMemoryUseInBytesBeforeSpill", 64);

    auto ctx = makeCompileCtx();

    // Build a scan of the [5,6,7,5,6,7,6,7,7] input array.
    auto [inputTag, inputVal] =
        stage_builder::makeValue(BSON_ARRAY(5 << 6 << 7 << 5 << 6 << 7 << 6 << 7 << 7));
    auto [scanSlot, scanStage] =
        generateVirtualScan(value::TagValueMaybeOwned::fromRaw(true, inputTag, inputVal));

    // Build a HashAggStage, group by the scanSlot and compute a simple count.
    auto countsSlot = generateSlotId();
    auto spillSlot = generateSlotId();
    auto stage =
        makeS<HashAggStage>(std::move(scanStage),
                            makeSV(scanSlot),
                            makeSV(generateSlotId()),
                            makeHashAggAccumulatorList(std::make_unique<CompiledHashAggAccumulator>(
                                countsSlot,
                                spillSlot,
                                makeFunction(EFn::kSum,
                                             makeE<EConstant>(value::TypeTags::NumberInt64,
                                                              value::bitcastFrom<int64_t>(1))),
                                makeFunction(EFn::kSum, makeVariable(spillSlot)))),
                            true,
                            boost::none,
                            /*allowDiskUse=*/true,
                            /*yieldPolicy=*/nullptr,
                            kEmptyPlanNodeId);

    // Prepare the tree and get the 'SlotAccessor' for the output slot.
    auto resultAccessor = prepareTree(ctx.get(), stage.get(), countsSlot);

    // Read in all of the results.
    std::set<int64_t> results;
    while (stage->getNext() == PlanState::ADVANCED) {
        auto [resTag, resVal] = resultAccessor->getViewOfValue();
        ASSERT_EQ(value::TypeTags::NumberInt64, resTag);
        ASSERT_TRUE(results.insert(value::bitcastFrom<int64_t>(resVal)).second);
    }

    // Check that the results match the expected.
    ASSERT_EQ(3, results.size());
    ASSERT_EQ(1, results.count(2));  // 2 of "5"s
    ASSERT_EQ(1, results.count(3));  // 3 of "6"s
    ASSERT_EQ(1, results.count(4));  // 4 of "7"s

    // Check that the spilling behavior matches the expected.
    auto stats = static_cast<const HashAggStats*>(stage->getSpecificStats());
    ASSERT_TRUE(stats->usedDisk);
    // Memory usage is estimated only every two rows at the most frequent. Also, we only start
    // spilling after estimating that the memory budget is exceeded. These two factors result in
    // fewer expected spills than there are input records, even though only one record fits in
    // memory at a time.
    ASSERT_EQ(stats->spillingStats.getSpills(), 3);
    // The input has one run of two consecutive values, so we expect to spill as many records as
    // there are input values minus one.
    ASSERT_EQ(stats->spillingStats.getSpilledRecords(), 8);

    checkMemoryStats(stage.get(), /*spill=*/true);
    stage->close();
}

TEST_F(HashAggStageTest, HashAggBasicCountNoSpillIfNoMemCheck) {
    // We estimate the size of result row like {int64, int64} at 50B. Set the memory threshold to
    // 64B so that exactly one row fits in memory and spill would be required. At the same time, set
    // the memory check bounds to exceed the number of processed records so the checks are never run
    // and the need to spill is never discovered.
    unittest::ServerParameterGuard maxMemoryLimit(
        "internalQuerySlotBasedExecutionHashAggApproxMemoryUseInBytesBeforeSpill", 64);
    unittest::ServerParameterGuard checkPerAdvanceAtMost(
        "internalQuerySlotBasedExecutionHashAggMemoryCheckPerAdvanceAtMost", 100);
    unittest::ServerParameterGuard checkPerAdvanceAtLeast(
        "internalQuerySlotBasedExecutionHashAggMemoryCheckPerAdvanceAtLeast", 100);

    auto ctx = makeCompileCtx();

    // Build a scan of the [5,6,7,5,6,7,6,7,7] input array.
    auto [inputTag, inputVal] =
        stage_builder::makeValue(BSON_ARRAY(5 << 6 << 7 << 5 << 6 << 7 << 6 << 7 << 7));
    auto [scanSlot, scanStage] =
        generateVirtualScan(value::TagValueMaybeOwned::fromRaw(true, inputTag, inputVal));

    // Build a HashAggStage, group by the scanSlot and compute a simple count.
    auto countsSlot = generateSlotId();
    auto spillSlot = generateSlotId();
    auto stage =
        makeS<HashAggStage>(std::move(scanStage),
                            makeSV(scanSlot),
                            makeSV(generateSlotId()),
                            makeHashAggAccumulatorList(std::make_unique<CompiledHashAggAccumulator>(
                                countsSlot,
                                spillSlot,
                                makeFunction(EFn::kSum,
                                             makeE<EConstant>(value::TypeTags::NumberInt64,
                                                              value::bitcastFrom<int64_t>(1))),
                                makeFunction(EFn::kSum, makeVariable(spillSlot)))),
                            true,
                            boost::none,
                            /*allowDiskUse=*/true,
                            /*yieldPolicy=*/nullptr,
                            kEmptyPlanNodeId);

    // Prepare the tree and get the 'SlotAccessor' for the output slot.
    auto resultAccessor = prepareTree(ctx.get(), stage.get(), countsSlot);

    // Read in all of the results.
    std::set<int64_t> results;
    while (stage->getNext() == PlanState::ADVANCED) {
        auto [resTag, resVal] = resultAccessor->getViewOfValue();
        ASSERT_EQ(value::TypeTags::NumberInt64, resTag);
        ASSERT_TRUE(results.insert(value::bitcastFrom<int64_t>(resVal)).second);
    }

    // Check that the results match the expected.
    ASSERT_EQ(3, results.size());
    ASSERT_EQ(1, results.count(2));  // 2 of "5"s
    ASSERT_EQ(1, results.count(3));  // 3 of "6"s
    ASSERT_EQ(1, results.count(4));  // 4 of "7"s

    // Check that it did not spill.
    auto stats = static_cast<const HashAggStats*>(stage->getSpecificStats());
    ASSERT_FALSE(stats->usedDisk);
    ASSERT_EQ(0, stats->spillingStats.getSpills());
    ASSERT_EQ(0, stats->spillingStats.getSpilledRecords());

    checkMemoryStats(stage.get(), /*spill=*/false);
    stage->close();
}

TEST_F(HashAggStageTest, HashAggBasicCountSpillDouble) {
    // We estimate the size of result row like {double, int64} at 50B. Set the memory threshold to
    // 64B so that exactly one row fits in memory.
    unittest::ServerParameterGuard maxMemoryLimit(
        "internalQuerySlotBasedExecutionHashAggApproxMemoryUseInBytesBeforeSpill", 64);

    auto ctx = makeCompileCtx();

    // Build a scan of the [5,6,7,5,6,7,6,7,7] input array.
    auto [inputTag, inputVal] = stage_builder::makeValue(
        BSON_ARRAY(5.0 << 6.0 << 7.0 << 5.0 << 6.0 << 7.0 << 6.0 << 7.0 << 7.0));
    auto [scanSlot, scanStage] =
        generateVirtualScan(value::TagValueMaybeOwned::fromRaw(true, inputTag, inputVal));

    // Build a HashAggStage, group by the scanSlot and compute a simple count.
    auto countsSlot = generateSlotId();
    auto spillSlot = generateSlotId();
    auto stage =
        makeS<HashAggStage>(std::move(scanStage),
                            makeSV(scanSlot),
                            makeSV(generateSlotId()),
                            makeHashAggAccumulatorList(std::make_unique<CompiledHashAggAccumulator>(
                                countsSlot,
                                spillSlot,
                                makeFunction(EFn::kSum,
                                             makeE<EConstant>(value::TypeTags::NumberInt64,
                                                              value::bitcastFrom<int64_t>(1))),
                                makeFunction(EFn::kSum, makeVariable(spillSlot)))),
                            true,
                            boost::none,
                            /*allowDiskUse=*/true,
                            /*yieldPolicy=*/nullptr,
                            kEmptyPlanNodeId);

    // Prepare the tree and get the 'SlotAccessor' for the output slot.
    auto resultAccessor = prepareTree(ctx.get(), stage.get(), countsSlot);

    // Read in all of the results.
    std::set<int64_t> results;
    while (stage->getNext() == PlanState::ADVANCED) {
        auto [resTag, resVal] = resultAccessor->getViewOfValue();
        ASSERT_EQ(value::TypeTags::NumberInt64, resTag);
        ASSERT_TRUE(results.insert(value::bitcastFrom<int64_t>(resVal)).second);
    }

    // Check that the results match the expected.
    ASSERT_EQ(3, results.size());
    ASSERT_EQ(1, results.count(2));  // 2 of "5.0"s
    ASSERT_EQ(1, results.count(3));  // 3 of "6.0"s
    ASSERT_EQ(1, results.count(4));  // 4 of "7.0"s

    // Check that the spilling behavior matches the expected.
    auto stats = static_cast<const HashAggStats*>(stage->getSpecificStats());
    ASSERT_TRUE(stats->usedDisk);
    // Memory usage is estimated only every two rows at the most frequent. Also, we only start
    // spilling after estimating that the memory budget is exceeded. These two factors result in
    // fewer expected spills than there are input records, even though only one record fits in
    // memory at a time.
    ASSERT_EQ(stats->spillingStats.getSpills(), 3);
    // The input has one run of two consecutive values, so we expect to spill as many records as
    // there are input values minus one.
    ASSERT_EQ(stats->spillingStats.getSpilledRecords(), 8);

    checkMemoryStats(stage.get(), /*spill=*/true);
    stage->close();
}

TEST_F(HashAggStageTest, HashAggBasicCountNoSpillWithNoGroupByDouble) {
    unittest::ServerParameterGuard maxMemoryLimit(
        "internalQuerySlotBasedExecutionHashAggApproxMemoryUseInBytesBeforeSpill", 128);

    auto ctx = makeCompileCtx();

    auto [inputTag, inputVal] =
        stage_builder::makeValue(BSON_ARRAY(1.0 << 2.0 << 3.0 << 4.0 << 5.0));
    auto [scanSlot, scanStage] =
        generateVirtualScan(value::TagValueMaybeOwned::fromRaw(true, inputTag, inputVal));

    // Build a HashAggStage, with an empty group by slot and compute a simple count.
    auto countsSlot = generateSlotId();
    auto spillSlot = generateSlotId();
    auto stage =
        makeS<HashAggStage>(std::move(scanStage),
                            makeSV(),
                            makeSV(),
                            makeHashAggAccumulatorList(std::make_unique<CompiledHashAggAccumulator>(
                                countsSlot,
                                spillSlot,
                                makeFunction(EFn::kSum,
                                             makeE<EConstant>(value::TypeTags::NumberInt64,
                                                              value::bitcastFrom<int64_t>(1))),
                                makeFunction(EFn::kSum, makeVariable(spillSlot)))),
                            true,
                            boost::none,
                            /*allowDiskUse=*/true,
                            /*yieldPolicy=*/nullptr,
                            kEmptyPlanNodeId);

    // Prepare the tree and get the 'SlotAccessor' for the output slot.
    auto resultAccessor = prepareTree(ctx.get(), stage.get(), countsSlot);

    // Read in all of the results.
    std::set<int64_t> results;
    while (stage->getNext() == PlanState::ADVANCED) {
        auto [resTag, resVal] = resultAccessor->getViewOfValue();
        ASSERT_EQ(value::TypeTags::NumberInt64, resTag);
        ASSERT_TRUE(results.insert(value::bitcastFrom<int64_t>(resVal)).second);
    }

    // Check that the results match the expected.
    ASSERT_EQ(1, results.size());
    ASSERT_EQ(1, results.count(5));

    // Check that the spilling behavior matches the expected.
    auto stats = static_cast<const HashAggStats*>(stage->getSpecificStats());
    ASSERT_FALSE(stats->usedDisk);
    ASSERT_EQ(0, stats->spillingStats.getSpills());
    ASSERT_EQ(0, stats->spillingStats.getSpilledRecords());

    // The group-by key is empty, so we never compute an estimate for the amount of memory.
    ASSERT_EQ(stage->getMemoryTracker()->peakTrackedMemoryBytes(), 0);
    ASSERT_EQ(stage->getMemoryTracker()->inUseTrackedMemoryBytes(), 0);

    stage->close();
}

TEST_F(HashAggStageTest, HashAggMultipleAccSpill) {
    // We estimate the size of result row like {double, int64} at 59B. Set the memory threshold to
    // 128B so that two rows fit in memory.
    unittest::ServerParameterGuard maxMemoryLimit(
        "internalQuerySlotBasedExecutionHashAggApproxMemoryUseInBytesBeforeSpill", 128);

    auto ctx = makeCompileCtx();

    // Build a scan of the [5,6,7,5,6,7,6,7,7] input array.
    auto [inputTag, inputVal] =
        stage_builder::makeValue(BSON_ARRAY(5 << 6 << 7 << 5 << 6 << 7 << 6 << 7 << 7));
    auto [scanSlot, scanStage] =
        generateVirtualScan(value::TagValueMaybeOwned::fromRaw(true, inputTag, inputVal));

    // Build a HashAggStage, group by the scanSlot and compute a simple count.
    auto countsSlot = generateSlotId();
    auto sumsSlot = generateSlotId();
    auto spillSlot1 = generateSlotId();
    auto spillSlot2 = generateSlotId();
    auto stage =
        makeS<HashAggStage>(std::move(scanStage),
                            makeSV(scanSlot),
                            makeSV(generateSlotId()),
                            makeHashAggAccumulatorList(
                                std::make_unique<CompiledHashAggAccumulator>(
                                    countsSlot,
                                    spillSlot1,
                                    makeFunction(EFn::kSum,
                                                 makeE<EConstant>(value::TypeTags::NumberInt64,
                                                                  value::bitcastFrom<int64_t>(1))),
                                    makeFunction(EFn::kSum, makeVariable(spillSlot1))),
                                std::make_unique<CompiledHashAggAccumulator>(
                                    sumsSlot,
                                    spillSlot2,
                                    makeFunction(EFn::kSum, makeVariable(scanSlot)),
                                    makeFunction(EFn::kSum, makeVariable(spillSlot2)))),
                            true,
                            boost::none,
                            /*allowDiskUse=*/true,
                            /*yieldPolicy=*/nullptr,
                            kEmptyPlanNodeId);

    // Prepare the tree and get the 'SlotAccessor' for the output slot.
    auto resultAccessors = prepareTree(ctx.get(), stage.get(), makeSV(countsSlot, sumsSlot));

    // Read in all of the results.
    std::set<std::pair<int64_t /*count*/, int32_t /*sum*/>> results;
    while (stage->getNext() == PlanState::ADVANCED) {
        auto [resCountTag, resCountVal] = resultAccessors[0]->getViewOfValue();
        ASSERT_EQ(value::TypeTags::NumberInt64, resCountTag);

        auto [resSumTag, resSumVal] = resultAccessors[1]->getViewOfValue();
        ASSERT_EQ(value::TypeTags::NumberInt32, resSumTag);

        ASSERT_TRUE(results
                        .insert(std::make_pair(value::bitcastFrom<int64_t>(resCountVal),
                                               value::bitcastFrom<int32_t>(resSumVal)))
                        .second);
    }

    // Check that the results match the expected.
    ASSERT_EQ(3, results.size());
    ASSERT_EQ(1, results.count(std::make_pair(2, 2 * 5)));  // 2 of "5"s
    ASSERT_EQ(1, results.count(std::make_pair(3, 3 * 6)));  // 3 of "6"s
    ASSERT_EQ(1, results.count(std::make_pair(4, 4 * 7)));  // 4 of "7"s

    // Check that the spilling behavior matches the expected.
    auto stats = static_cast<const HashAggStats*>(stage->getSpecificStats());
    ASSERT_TRUE(stats->usedDisk);
    ASSERT_EQ(stats->spillingStats.getSpills(), 3);
    // The input has one run of two consecutive values, so we expect to spill as many records as
    // there are input values minus one.
    ASSERT_EQ(stats->spillingStats.getSpilledRecords(), 8);

    checkMemoryStats(stage.get(), /*spill=*/true);
    stage->close();
}

TEST_F(HashAggStageTest, HashAggMultipleAccSpillAllToDisk) {
    // Set available memory to 1 byte so all aggregated rows have to be spilled.
    unittest::ServerParameterGuard maxMemoryLimit(
        "internalQuerySlotBasedExecutionHashAggApproxMemoryUseInBytesBeforeSpill", 1);

    auto ctx = makeCompileCtx();

    // Build a scan of the [5,6,7,5,6,7,6,7,7] input array.
    auto [inputTag, inputVal] =
        stage_builder::makeValue(BSON_ARRAY(5 << 6 << 7 << 5 << 6 << 7 << 6 << 7 << 7));
    auto [scanSlot, scanStage] =
        generateVirtualScan(value::TagValueMaybeOwned::fromRaw(true, inputTag, inputVal));

    // Build a HashAggStage, group by the scanSlot and compute a simple count.
    auto countsSlot = generateSlotId();
    auto sumsSlot = generateSlotId();
    auto spillSlot1 = generateSlotId();
    auto spillSlot2 = generateSlotId();
    auto stage =
        makeS<HashAggStage>(std::move(scanStage),
                            makeSV(scanSlot),
                            makeSV(generateSlotId()),
                            makeHashAggAccumulatorList(
                                std::make_unique<CompiledHashAggAccumulator>(
                                    countsSlot,
                                    spillSlot1,
                                    makeFunction(EFn::kSum,
                                                 makeE<EConstant>(value::TypeTags::NumberInt64,
                                                                  value::bitcastFrom<int64_t>(1))),
                                    makeFunction(EFn::kSum, makeVariable(spillSlot1))),
                                std::make_unique<CompiledHashAggAccumulator>(
                                    sumsSlot,
                                    spillSlot2,
                                    makeFunction(EFn::kSum, makeVariable(scanSlot)),
                                    makeFunction(EFn::kSum, makeVariable(spillSlot2)))),
                            true,
                            boost::none,
                            true,  // allowDiskUse=true
                            /*yieldPolicy=*/nullptr,
                            kEmptyPlanNodeId);

    // Prepare the tree and get the 'SlotAccessor' for the output slot.
    auto resultAccessors = prepareTree(ctx.get(), stage.get(), makeSV(countsSlot, sumsSlot));

    // Read in all of the results.
    std::set<std::pair<int64_t /*count*/, int32_t /*sum*/>> results;
    while (stage->getNext() == PlanState::ADVANCED) {
        auto [resCountTag, resCountVal] = resultAccessors[0]->getViewOfValue();
        ASSERT_EQ(value::TypeTags::NumberInt64, resCountTag);

        auto [resSumTag, resSumVal] = resultAccessors[1]->getViewOfValue();
        ASSERT_EQ(value::TypeTags::NumberInt32, resSumTag);

        ASSERT_TRUE(results
                        .insert(std::make_pair(value::bitcastFrom<int64_t>(resCountVal),
                                               value::bitcastFrom<int32_t>(resSumVal)))
                        .second);
    }

    // Check that the results match the expected.
    ASSERT_EQ(3, results.size());
    ASSERT_EQ(1, results.count(std::make_pair(2, 2 * 5)));  // 2 of "5"s
    ASSERT_EQ(1, results.count(std::make_pair(3, 3 * 6)));  // 3 of "6"s
    ASSERT_EQ(1, results.count(std::make_pair(4, 4 * 7)));  // 4 of "7"s

    // Check that the spilling behavior matches the expected.
    auto stats = static_cast<const HashAggStats*>(stage->getSpecificStats());
    ASSERT_TRUE(stats->usedDisk);
    // We expect each incoming value to result in a spill of a single record.
    ASSERT_EQ(stats->spillingStats.getSpills(), 9);
    ASSERT_EQ(stats->spillingStats.getSpilledRecords(), 9);

    checkMemoryStats(stage.get(), /*spill=*/true);
    stage->close();
}

TEST_F(HashAggStageTest, HashAggMultipleAccForceSpill) {
    auto ctx = makeCompileCtx();

    // Build a scan of the [5,6,7,5,6,7,6,7,7] input array.
    auto [inputTag, inputVal] =
        stage_builder::makeValue(BSON_ARRAY(5 << 6 << 7 << 5 << 6 << 7 << 6 << 7 << 7));
    auto [scanSlot, scanStage] =
        generateVirtualScan(value::TagValueMaybeOwned::fromRaw(true, inputTag, inputVal));

    // Build a HashAggStage, group by the scanSlot and compute a simple count.
    auto countsSlot = generateSlotId();
    auto sumsSlot = generateSlotId();
    auto spillSlot1 = generateSlotId();
    auto spillSlot2 = generateSlotId();
    auto stage =
        makeS<HashAggStage>(std::move(scanStage),
                            makeSV(scanSlot),
                            makeSV(generateSlotId()),
                            makeHashAggAccumulatorList(
                                std::make_unique<CompiledHashAggAccumulator>(
                                    countsSlot,
                                    spillSlot1,
                                    makeFunction(EFn::kSum,
                                                 makeE<EConstant>(value::TypeTags::NumberInt64,
                                                                  value::bitcastFrom<int64_t>(1))),
                                    makeFunction(EFn::kSum, makeVariable(spillSlot1))),
                                std::make_unique<CompiledHashAggAccumulator>(
                                    sumsSlot,
                                    spillSlot2,
                                    makeFunction(EFn::kSum, makeVariable(scanSlot)),
                                    makeFunction(EFn::kSum, makeVariable(spillSlot2)))),
                            true,
                            boost::none,
                            /*allowDiskUse=*/true,
                            /*yieldPolicy=*/nullptr,
                            kEmptyPlanNodeId);

    // Prepare the tree and get the 'SlotAccessor' for the output slot.
    auto resultAccessors = prepareTree(ctx.get(), stage.get(), makeSV(countsSlot, sumsSlot));

    // Read in all of the results.
    std::set<std::pair<int64_t /*count*/, int32_t /*sum*/>> results;
    bool firstForceSpill = true;
    bool secondForceSpill = true;
    while (stage->getNext() == PlanState::ADVANCED) {
        auto [resCountTag, resCountVal] = resultAccessors[0]->getViewOfValue();
        ASSERT_EQ(value::TypeTags::NumberInt64, resCountTag);

        auto [resSumTag, resSumVal] = resultAccessors[1]->getViewOfValue();
        ASSERT_EQ(value::TypeTags::NumberInt32, resSumTag);

        ASSERT_TRUE(results
                        .insert(std::make_pair(value::bitcastFrom<int64_t>(resCountVal),
                                               value::bitcastFrom<int32_t>(resSumVal)))
                        .second);

        if (firstForceSpill) {
            // Make sure it has not spilled already.
            auto stats = static_cast<const HashAggStats*>(stage->getSpecificStats());
            ASSERT_FALSE(stats->usedDisk);
            ASSERT_EQ(0, stats->spillingStats.getSpills());
            ASSERT_EQ(0, stats->spillingStats.getSpilledRecords());

            SpillingStats expectedSpillingStats;
            expectedSpillingStats.incrementSpills();
            // There are three records in total and one has been already consumed.
            expectedSpillingStats.incrementSpilledRecords(2);
            runAndAssertForceSpill(stage.get(), expectedSpillingStats);

            firstForceSpill = false;
        } else if (secondForceSpill) {
            auto statsBeforeForceSpill =
                static_cast<const HashAggStats*>(stage->getSpecificStats());
            runAndAssertForceSpill(stage.get(), statsBeforeForceSpill->spillingStats);
            secondForceSpill = false;
        }
    }

    // Check that the results match the expected.
    ASSERT_EQ(3, results.size());
    ASSERT_EQ(1, results.count(std::make_pair(2, 2 * 5)));  // 2 of "5"s
    ASSERT_EQ(1, results.count(std::make_pair(3, 3 * 6)));  // 3 of "6"s
    ASSERT_EQ(1, results.count(std::make_pair(4, 4 * 7)));  // 4 of "7"s

    // Check that the spilling behavior matches the expected.
    // Check that the spilling behavior matches the expected.
    auto stats = static_cast<const HashAggStats*>(stage->getSpecificStats());
    ASSERT_TRUE(stats->usedDisk);
    ASSERT_EQ(1, stats->spillingStats.getSpills());
    ASSERT_EQ(2, stats->spillingStats.getSpilledRecords());

    checkMemoryStats(stage.get(), /*spill=*/true);
    stage->close();
}

TEST_F(HashAggStageTest, HashAggMultipleAccForceSpillAfterSpill) {
    // We estimate the size of result row like {double, int64} at 59B. Set the memory threshold to
    // 128B so that two rows fit in memory.
    unittest::ServerParameterGuard maxMemoryLimit(
        "internalQuerySlotBasedExecutionHashAggApproxMemoryUseInBytesBeforeSpill", 128);

    auto ctx = makeCompileCtx();

    // Build a scan of the [5,6,7,5,6,7,6,7,7] input array.
    auto [inputTag, inputVal] =
        stage_builder::makeValue(BSON_ARRAY(5 << 6 << 7 << 5 << 6 << 7 << 6 << 7 << 7));
    auto [scanSlot, scanStage] =
        generateVirtualScan(value::TagValueMaybeOwned::fromRaw(true, inputTag, inputVal));

    // Build a HashAggStage, group by the scanSlot and compute a simple count.
    auto countsSlot = generateSlotId();
    auto sumsSlot = generateSlotId();
    auto spillSlot1 = generateSlotId();
    auto spillSlot2 = generateSlotId();
    auto stage =
        makeS<HashAggStage>(std::move(scanStage),
                            makeSV(scanSlot),
                            makeSV(generateSlotId()),
                            makeHashAggAccumulatorList(
                                std::make_unique<CompiledHashAggAccumulator>(
                                    countsSlot,
                                    spillSlot1,
                                    makeFunction(EFn::kSum,
                                                 makeE<EConstant>(value::TypeTags::NumberInt64,
                                                                  value::bitcastFrom<int64_t>(1))),
                                    makeFunction(EFn::kSum, makeVariable(spillSlot1))),
                                std::make_unique<CompiledHashAggAccumulator>(
                                    sumsSlot,
                                    spillSlot2,
                                    makeFunction(EFn::kSum, makeVariable(scanSlot)),
                                    makeFunction(EFn::kSum, makeVariable(spillSlot2)))),
                            true,
                            boost::none,
                            /*allowDiskUse=*/true,
                            /*yieldPolicy=*/nullptr,
                            kEmptyPlanNodeId);

    // Prepare the tree and get the 'SlotAccessor' for the output slot.
    auto resultAccessors = prepareTree(ctx.get(), stage.get(), makeSV(countsSlot, sumsSlot));

    // Read in all of the results.
    std::set<std::pair<int64_t /*count*/, int32_t /*sum*/>> results;
    bool forceSpill = true;
    while (stage->getNext() == PlanState::ADVANCED) {
        auto [resCountTag, resCountVal] = resultAccessors[0]->getViewOfValue();
        ASSERT_EQ(value::TypeTags::NumberInt64, resCountTag);

        auto [resSumTag, resSumVal] = resultAccessors[1]->getViewOfValue();
        ASSERT_EQ(value::TypeTags::NumberInt32, resSumTag);

        ASSERT_TRUE(results
                        .insert(std::make_pair(value::bitcastFrom<int64_t>(resCountVal),
                                               value::bitcastFrom<int32_t>(resSumVal)))
                        .second);

        if (forceSpill) {
            auto stats = static_cast<const HashAggStats*>(stage->getSpecificStats());
            runAndAssertForceSpill(stage.get(), stats->spillingStats);
            forceSpill = false;
        }
    }

    // Check that the results match the expected.
    ASSERT_EQ(3, results.size());
    ASSERT_EQ(1, results.count(std::make_pair(2, 2 * 5)));  // 2 of "5"s
    ASSERT_EQ(1, results.count(std::make_pair(3, 3 * 6)));  // 3 of "6"s
    ASSERT_EQ(1, results.count(std::make_pair(4, 4 * 7)));  // 4 of "7"s

    // Check that the spilling behavior matches the expected.
    auto stats = static_cast<const HashAggStats*>(stage->getSpecificStats());
    ASSERT_TRUE(stats->usedDisk);
    ASSERT_EQ(stats->spillingStats.getSpills(), 3);
    // The input has one run of two consecutive values, so we expect to spill as many records as
    // there are input values minus one.
    ASSERT_EQ(stats->spillingStats.getSpilledRecords(), 8);

    checkMemoryStats(stage.get(), /*spill=*/true);
    stage->close();
}

TEST_F(HashAggStageTest, HashAggSum10Groups) {
    // Changing the query knobs to always re-estimate the hash table size in HashAgg and spill when
    // estimated size is >= 128. This should spilt the number of ints between the hash table and
    // the record store somewhat evenly.
    const auto memLimit = 128;
    unittest::ServerParameterGuard maxMemoryLimit(
        "internalQuerySlotBasedExecutionHashAggApproxMemoryUseInBytesBeforeSpill", memLimit);

    auto ctx = makeCompileCtx();

    // Build an array with sums over 100 congruence groups.
    BSONArrayBuilder builder;
    stdx::unordered_map<int, int> sums;
    for (int i = 0; i < 10 * memLimit; ++i) {
        auto val = i % 10;
        auto [it, inserted] = sums.try_emplace(val, val);
        if (!inserted) {
            it->second += val;
        }
        builder.append(val);
    }

    auto [inputTag, inputVal] = stage_builder::makeValue(BSONArray(builder.done()));
    auto [scanSlot, scanStage] =
        generateVirtualScan(value::TagValueMaybeOwned::fromRaw(true, inputTag, inputVal));

    // Build a HashAggStage, group by the scanSlot and compute a sum for each group.
    auto groupByOutSlot = generateSlotId();
    auto sumsSlot = generateSlotId();
    auto spillSlot = generateSlotId();
    auto stage =
        makeS<HashAggStage>(std::move(scanStage),
                            makeSV(scanSlot),
                            makeSV(groupByOutSlot),
                            makeHashAggAccumulatorList(std::make_unique<CompiledHashAggAccumulator>(
                                sumsSlot,
                                spillSlot,
                                makeFunction(EFn::kSum, makeVariable(scanSlot)),
                                makeFunction(EFn::kSum, makeVariable(spillSlot)))),
                            true,
                            boost::none,
                            true,  // allowDiskUse=true
                            /*yieldPolicy=*/nullptr,
                            kEmptyPlanNodeId);

    // Prepare the tree and get the 'SlotAccessor' for the output slot.
    auto resultAccessors = prepareTree(ctx.get(), stage.get(), makeSV(groupByOutSlot, sumsSlot));

    while (stage->getNext() == PlanState::ADVANCED) {
        auto [resGroupByTag, resGroupByVal] = resultAccessors[0]->getViewOfValue();
        auto [resSumTag, resSumVal] = resultAccessors[1]->getViewOfValue();
        auto it = sums.find(value::bitcastTo<int>(resGroupByVal));
        ASSERT_TRUE(it != sums.end());
        ASSERT_SBE_VALUE_EQ(resSumTag,
                            resSumVal,
                            value::TypeTags::NumberInt32,
                            value::bitcastFrom<int>(it->second));
    }
    checkMemoryStats(stage.get(), /*spill=*/true);
    stage->close();
}

TEST_F(HashAggStageTest, HashAggBasicCountWithRecordIds) {
    auto ctx = makeCompileCtx();

    // Build a scan of a few record ids.
    std::vector<int64_t> ids{10, 999, 10, 999, 1, 999, 8589869056, 999, 10, 8589869056};
    auto [inputTag, inputVal] = sbe::value::makeNewArray();
    auto testData = sbe::value::getArrayView(inputVal);
    for (auto id : ids) {
        auto [ridTag, ridVal] = sbe::value::makeNewRecordId(id);
        testData->push_back_raw(ridTag, ridVal);
    }
    auto [scanSlot, scanStage] =
        generateVirtualScan(value::TagValueMaybeOwned::fromRaw(true, inputTag, inputVal));

    // Build a HashAggStage, group by the scanSlot and compute a simple count.
    auto groupByOutSlot = generateSlotId();
    auto countsSlot = generateSlotId();
    auto spillSlot = generateSlotId();
    auto stage =
        makeS<HashAggStage>(std::move(scanStage),
                            makeSV(scanSlot),
                            makeSV(groupByOutSlot),
                            makeHashAggAccumulatorList(std::make_unique<CompiledHashAggAccumulator>(
                                countsSlot,
                                spillSlot,
                                makeFunction(EFn::kSum,
                                             makeE<EConstant>(value::TypeTags::NumberInt64,
                                                              value::bitcastFrom<int64_t>(1))),
                                makeFunction(EFn::kSum, makeVariable(spillSlot)))),
                            true,
                            boost::none,
                            true,  // allowDiskUse=true
                            /*yieldPolicy=*/nullptr,
                            kEmptyPlanNodeId);

    // Prepare the tree and get the 'SlotAccessor' for the output slot.
    auto resultAccessors = prepareTree(ctx.get(), stage.get(), makeSV(groupByOutSlot, countsSlot));

    // Read in all of the results.
    std::map<int64_t /*id*/, int64_t /*count*/> results;
    while (stage->getNext() == PlanState::ADVANCED) {
        auto [resScanTag, resScanVal] = resultAccessors[0]->getViewOfValue();
        ASSERT_EQ(value::TypeTags::RecordId, resScanTag);

        auto [resTag, resVal] = resultAccessors[1]->getViewOfValue();
        ASSERT_EQ(value::TypeTags::NumberInt64, resTag);

        auto inserted = results.insert(std::make_pair(
            value::bitcastFrom<int64_t>(sbe::value::getRecordIdView(resScanVal)->getLong()),
            value::bitcastFrom<int64_t>(resVal)));
        ASSERT_TRUE(inserted.second);
    }

    // Assert that the results are as expected.
    ASSERT_EQ(4, results.size());
    ASSERT_EQ(1, results[1]);
    ASSERT_EQ(2, results[8589869056]);
    ASSERT_EQ(3, results[10]);
    ASSERT_EQ(4, results[999]);

    checkMemoryStats(stage.get(), /*spill=*/false);
    stage->close();
}

TEST_F(HashAggStageTest, SpillWriteLoopChecksForInterrupt) {
    auto ctx = makeCompileCtx();

    BSONArrayBuilder bab;
    for (int i = 0; i < 2000; ++i) {
        bab.append(i);
    }
    value::TagValueOwned inputOwned =
        value::TagValueOwned::fromRaw(stage_builder::makeValue(bab.arr()));
    auto [scanSlot, scanStage] = generateVirtualScan(std::move(inputOwned));

    auto [countsSlot, stage] = makeCountHashAgg(std::move(scanStage), scanSlot);
    std::ignore = prepareTree(ctx.get(), stage.get(), countsSlot);

    // The first result consumes one in-memory row; the remaining 1999 rows are still in the hash
    // table when the spill is forced.
    ASSERT_EQ(PlanState::ADVANCED, stage->getNext());

    SpillingStats expectedSpillingStats;
    expectedSpillingStats.incrementSpills();
    expectedSpillingStats.incrementSpilledRecords(1999);

    auto* opCtx = operationContext();
    const auto checksBefore = opCtx->numInterruptChecks();
    runAndAssertForceSpill(stage.get(), expectedSpillingStats);
    const auto checksDelta = opCtx->numInterruptChecks() - checksBefore;

    // Allow slack for the checker's kInterruptCheckPeriod amortization.
    ASSERT_GTE(checksDelta, 1999 / PlanStage::kInterruptCheckPeriod / 2);

    size_t numResults = 1;
    while (stage->getNext() == PlanState::ADVANCED) {
        numResults++;
    }
    ASSERT_EQ(2000u, numResults);
    stage->close();
}

TEST_F(HashAggStageTest, SavedForceSpillDoesNotYieldWithAutoYieldPolicy) {
    unittest::ServerParameterGuard yieldIterations("internalQueryExecYieldIterations", 1);
    resetYieldPolicy();
    auto ctx = makeCompileCtx();

    constexpr int kInputs = 300;
    BSONArrayBuilder bab;
    for (int i = 0; i < kInputs; ++i) {
        bab.append(i);
    }
    value::TagValueOwned inputOwned =
        value::TagValueOwned::fromRaw(stage_builder::makeValue(bab.arr()));
    auto [scanSlot, scanStage] = generateVirtualScan(std::move(inputOwned));
    auto [countsSlot, stage] = makeCountHashAgg(std::move(scanStage), scanSlot, getYieldPolicy());
    std::ignore = prepareTree(ctx.get(), stage.get(), countsSlot);

    ASSERT_EQ(PlanState::ADVANCED, stage->getNext());
    stage->saveState();
    const auto yieldsBeforeForceSpill = stage->getCommonStats()->yields;

    // This must not yield or recursively save the registered, already-saved plan.
    stage->forceSpill(nullptr);

    ASSERT_EQ(yieldsBeforeForceSpill, stage->getCommonStats()->yields);
    const auto* stats = static_cast<const HashAggStats*>(stage->getSpecificStats());
    ASSERT_TRUE(stats->usedDisk);
    ASSERT_EQ(kInputs - 1, stats->spillingStats.getSpilledRecords());
    stage->restoreState();
    stage->close();
}

TEST_F(HashAggStageTest, SavedForceSpillUsesPassedYieldPolicy) {
    unittest::ServerParameterGuard yieldIterations("internalQueryExecYieldIterations", 1);
    TrackingInterruptOnlyYieldPolicy yieldPolicy{operationContext()};
    auto ctx = makeCompileCtx();

    constexpr int kInputs = 300;
    BSONArrayBuilder bab;
    for (int i = 0; i < kInputs; ++i) {
        bab.append(i);
    }
    value::TagValueOwned inputOwned =
        value::TagValueOwned::fromRaw(stage_builder::makeValue(bab.arr()));
    auto [scanSlot, scanStage] = generateVirtualScan(std::move(inputOwned));
    auto [countsSlot, stage] = makeCountHashAgg(std::move(scanStage), scanSlot);
    auto resultAccessor = prepareTree(ctx.get(), stage.get(), countsSlot);

    stage->saveState();
    const auto yieldsBeforeForceSpill = stage->getCommonStats()->yields;

    // The stage itself has no yield policy. The interrupt-only policy passed to forceSpill() must
    // be invoked for every spill write without yielding the saved plan.
    stage->forceSpill(&yieldPolicy);

    const auto* stats = static_cast<const HashAggStats*>(stage->getSpecificStats());
    ASSERT_TRUE(stats->usedDisk);
    ASSERT_EQ(kInputs, stats->spillingStats.getSpilledRecords());
    ASSERT_EQ(yieldsBeforeForceSpill, stage->getCommonStats()->yields);
    ASSERT_GTE(yieldPolicy.numCalls, static_cast<size_t>(stats->spillingStats.getSpilledRecords()));

    stage->restoreState();
    size_t numResults = 0;
    while (stage->getNext() == PlanState::ADVANCED) {
        auto [resTag, resVal] = resultAccessor->getViewOfValue();
        ASSERT_EQ(value::TypeTags::NumberInt64, resTag);
        ASSERT_EQ(value::bitcastFrom<int64_t>(resVal), 1);
        ++numResults;
    }
    ASSERT_EQ(static_cast<size_t>(kInputs), numResults);
    stage->close();
}

TEST_F(HashAggStageTest, SpillWriteLoopYields) {
    unittest::ServerParameterGuard yieldIterations("internalQueryExecYieldIterations", 1);
    resetYieldPolicy();
    unittest::ServerParameterGuard maxMemoryLimit(
        "internalQuerySlotBasedExecutionHashAggApproxMemoryUseInBytesBeforeSpill", 64);

    constexpr int kInputs = 300;
    BSONArrayBuilder bab;
    for (int i = 0; i < kInputs; ++i) {
        bab.append(i);
    }
    value::TagValueOwned inputOwned =
        value::TagValueOwned::fromRaw(stage_builder::makeValue(bab.arr()));
    auto [scanSlot, scanStage] = generateVirtualScan(std::move(inputOwned));
    auto [countsSlot, stage] = makeCountHashAgg(std::move(scanStage), scanSlot, getYieldPolicy());

    auto ctx = makeCompileCtx();
    auto resultAccessor = prepareTree(ctx.get(), stage.get(), countsSlot);

    // open() consumes the entire input. These yields can only come from the spill write loops.
    ASSERT_GT(stage->getCommonStats()->yields, 0);

    size_t numResults = 0;
    while (stage->getNext() == PlanState::ADVANCED) {
        auto [resTag, resVal] = resultAccessor->getViewOfValue();
        ASSERT_EQ(value::TypeTags::NumberInt64, resTag);
        ASSERT_EQ(value::bitcastFrom<int64_t>(resVal), 1);
        ++numResults;
    }
    ASSERT_EQ(numResults, static_cast<size_t>(kInputs));
    stage->close();
}

TEST_F(HashAggStageTest, EmptySpillPropagatesInterruptAfterCleanup) {
    auto ctx = makeCompileCtx();
    auto input = value::TagValueOwned::fromRaw(stage_builder::makeValue(BSON_ARRAY(1)));
    auto [scanSlot, scanStage] = generateVirtualScan(std::move(input));
    auto [countsSlot, stage] = makeCountHashAgg(std::move(scanStage), scanSlot);
    std::ignore = prepareTree(ctx.get(), stage.get(), countsSlot);
    ASSERT_EQ(stage->getNext(), PlanState::ADVANCED);
    stage->saveState();
    operationContext()->markKilled();
    ASSERT_THROWS_CODE(stage->forceSpill(nullptr), DBException, ErrorCodes::Interrupted);
    ASSERT_EQ(stage->getMemoryTracker()->inUseTrackedMemoryBytes(), 0);
    stage->close();
}

TEST_F(HashAggStageTest, SpilledMergeLoopChecksForInterruptEveryIteration) {
    // A result row like {int64, int64} is estimated at ~50B; a 64B threshold keeps about one row
    // in memory so the build phase spills continuously (same setup as HashAggBasicCountSpill).
    unittest::ServerParameterGuard maxMemoryLimit(
        "internalQuerySlotBasedExecutionHashAggApproxMemoryUseInBytesBeforeSpill", 64);

    auto ctx = makeCompileCtx();

    // Repeated spills create many partials for the same keys.
    constexpr int kInputs = 300;
    constexpr int kKeys = 3;
    BSONArrayBuilder bab;
    for (int i = 0; i < kInputs; ++i) {
        bab.append(i % kKeys);
    }
    value::TagValueOwned inputOwned =
        value::TagValueOwned::fromRaw(stage_builder::makeValue(bab.arr()));
    auto [scanSlot, scanStage] = generateVirtualScan(std::move(inputOwned));

    auto [countsSlot, stage] = makeCountHashAgg(std::move(scanStage), scanSlot);
    auto resultAccessor = prepareTree(ctx.get(), stage.get(), countsSlot);

    auto* opCtx = operationContext();
    const auto checksBefore = opCtx->numInterruptChecks();

    int64_t totalCount = 0;
    size_t numResults = 0;
    while (stage->getNext() == PlanState::ADVANCED) {
        auto [resTag, resVal] = resultAccessor->getViewOfValue();
        ASSERT_EQ(value::TypeTags::NumberInt64, resTag);
        totalCount += value::bitcastFrom<int64_t>(resVal);
        numResults++;
    }
    ASSERT_EQ(static_cast<size_t>(kKeys), numResults);
    ASSERT_EQ(static_cast<int64_t>(kInputs), totalCount);

    const auto checksDelta = opCtx->numInterruptChecks() - checksBefore;

    auto* stats = static_cast<const HashAggStats*>(stage->getSpecificStats());
    ASSERT_TRUE(stats->usedDisk);
    // All spilled records except the first are read inside the checked loop.
    ASSERT_GT(stats->spillingStats.getSpilledRecords(), kInputs / 2);
    ASSERT_GTE(checksDelta, stats->spillingStats.getSpilledRecords() - 1);

    stage->close();
}

TEST_F(HashAggStageTest, SpilledMergeLoopYields) {
    unittest::ServerParameterGuard yieldIterations("internalQueryExecYieldIterations", 1);
    resetYieldPolicy();
    // A result row like {int64, int64} is estimated at ~50B; a 64B threshold keeps about one row
    // in memory so the build phase spills continuously (same setup as HashAggBasicCountSpill).
    unittest::ServerParameterGuard maxMemoryLimit(
        "internalQuerySlotBasedExecutionHashAggApproxMemoryUseInBytesBeforeSpill", 64);

    auto ctx = makeCompileCtx();

    // Repeated spills create many partials for the same keys.
    constexpr int kInputs = 300;
    constexpr int kKeys = 3;
    BSONArrayBuilder bab;
    for (int i = 0; i < kInputs; ++i) {
        bab.append(i % kKeys);
    }
    value::TagValueOwned inputOwned =
        value::TagValueOwned::fromRaw(stage_builder::makeValue(bab.arr()));
    auto [scanSlot, scanStage] = generateVirtualScan(std::move(inputOwned));

    auto [countsSlot, stage] = makeCountHashAgg(std::move(scanStage), scanSlot, getYieldPolicy());
    auto resultAccessor = prepareTree(ctx.get(), stage.get(), countsSlot);
    const auto yieldsBeforeMerging = stage->getCommonStats()->yields;

    int64_t totalCount = 0;
    size_t numResults = 0;
    while (stage->getNext() == PlanState::ADVANCED) {
        auto [resTag, resVal] = resultAccessor->getViewOfValue();
        ASSERT_EQ(value::TypeTags::NumberInt64, resTag);
        totalCount += value::bitcastFrom<int64_t>(resVal);
        numResults++;
    }
    ASSERT_EQ(static_cast<size_t>(kKeys), numResults);
    ASSERT_EQ(static_cast<int64_t>(kInputs), totalCount);

    auto* stats = static_cast<const HashAggStats*>(stage->getSpecificStats());
    ASSERT_TRUE(stats->usedDisk);
    // All spilled records except the first are read inside the merge loop.
    ASSERT_GT(stats->spillingStats.getSpilledRecords(), kInputs / 2);
    ASSERT_GTE(stage->getCommonStats()->yields - yieldsBeforeMerging,
               stats->spillingStats.getSpilledRecords() - 1);

    stage->close();
}

TEST_F(HashAggStageTest, SpillLargeArrayChecksForInterruptWithinRecord) {
    constexpr int kGroups = 4;
    constexpr int kValuesPerGroup = 4096;
    constexpr int64_t kInterruptCheckIntervalInElements = 128;

    BSONArrayBuilder rows;
    for (int group = 0; group < kGroups; ++group) {
        for (int val = 0; val < kValuesPerGroup; ++val) {
            rows.append(BSON_ARRAY(group << val));
        }
    }

    auto [scanSlots, scanStage] = generateVirtualScanMulti(2, rows.arr());
    auto valuesSlot = generateSlotId();
    auto spillSlot = generateSlotId();
    auto stage =
        makeS<HashAggStage>(std::move(scanStage),
                            makeSV(scanSlots[0]),
                            makeSV(generateSlotId()),
                            makeHashAggAccumulatorList(std::make_unique<CompiledHashAggAccumulator>(
                                valuesSlot,
                                spillSlot,
                                makeFunction(EFn::kAddToArray, makeVariable(scanSlots[1])),
                                makeFunction(EFn::kConcatArrays, makeVariable(spillSlot)))),
                            true,
                            boost::none,
                            true /* allowDiskUse */,
                            nullptr /* yieldPolicy */,
                            kEmptyPlanNodeId);

    auto ctx = makeCompileCtx();
    auto valuesAccessor = prepareTree(ctx.get(), stage.get(), valuesSlot);

    // The first result consumes one group, leaving the other groups available to force-spill.
    ASSERT_EQ(PlanState::ADVANCED, stage->getNext());
    auto [resTag, resVal] = valuesAccessor->getViewOfValue();
    ASSERT_EQ(value::TypeTags::Array, resTag);
    ASSERT_EQ(static_cast<size_t>(kValuesPerGroup), value::getArrayView(resVal)->size());

    constexpr int kSpilledRecords = kGroups - 1;
    SpillingStats expectedSpillingStats;
    expectedSpillingStats.incrementSpills();
    expectedSpillingStats.incrementSpilledRecords(kSpilledRecords);

    auto* opCtx = operationContext();
    const auto writeChecksBefore = opCtx->numInterruptChecks();
    runAndAssertForceSpill(stage.get(), expectedSpillingStats);
    const auto writeChecksDelta = opCtx->numInterruptChecks() - writeChecksBefore;

    // Each spilled record contains one large array. Require more checks than the outer spill and
    // merge loops can provide on their own, allowing slack for the interval-based checks.
    constexpr int64_t kExpectedArrayChecks =
        kSpilledRecords * kValuesPerGroup / kInterruptCheckIntervalInElements;
    ASSERT_GTE(writeChecksDelta, kExpectedArrayChecks / 2);

    const auto readChecksBefore = opCtx->numInterruptChecks();
    size_t numResults = 1;
    while (stage->getNext() == PlanState::ADVANCED) {
        auto [tag, val] = valuesAccessor->getViewOfValue();
        ASSERT_EQ(value::TypeTags::Array, tag);
        ASSERT_EQ(static_cast<size_t>(kValuesPerGroup), value::getArrayView(val)->size());
        ++numResults;
    }
    const auto readChecksDelta = opCtx->numInterruptChecks() - readChecksBefore;

    ASSERT_EQ(static_cast<size_t>(kGroups), numResults);
    ASSERT_GTE(readChecksDelta, kExpectedArrayChecks / 2);
    stage->close();
}

class HashAggDelinquencyTest : public HashAggStageTest {
public:
    Options makeServiceContextOptions() override {
        return HashAggStageTest::makeServiceContextOptions().useMockTickSource(true);
    }
};

TEST_F(HashAggDelinquencyTest, SpillClearExcludesOnlyDestruction) {
    unittest::ServerParameterGuard interval("overdueInterruptCheckIntervalMillis", 10);
    auto ctx = makeCompileCtx();
    auto input = value::TagValueOwned::fromRaw(stage_builder::makeValue(BSON_ARRAY(1 << 2)));
    auto [scanSlot, scanStage] = generateVirtualScan(std::move(input));
    auto [countsSlot, stage] = makeCountHashAgg(std::move(scanStage), scanSlot);
    std::ignore = prepareTree(ctx.get(), stage.get(), countsSlot);
    ASSERT_EQ(stage->getNext(), PlanState::ADVANCED);
    stage->saveState();

    auto* opCtx = operationContext();
    auto* ticks = static_cast<TickSourceMock<>*>(getServiceContext()->getTickSource());
    opCtx->trackOverdueInterruptChecks(ticks->getTicks());
    const auto* stats = opCtx->overdueInterruptCheckStats();
    ticks->advance(Milliseconds{20});
    const auto before = ticks->getTicks();
    ticks->setAdvanceOnRead(Milliseconds{5});
    stage->forceSpill(nullptr);
    ticks->setAdvanceOnRead(Milliseconds{0});
    ASSERT_EQ(stage->getMemoryTracker()->inUseTrackedMemoryBytes(), 0);
    ASSERT_EQ(stats->overdueInterruptChecks.loadRelaxed(), 1);
    ASSERT_EQ(stats->overdueAccumulator.loadRelaxed(), Milliseconds{10});
    ASSERT_GT(stats->interruptCheckWindowStartTime, before);
    std::ignore = opCtx->checkForInterruptNoAssert();
    ASSERT_EQ(stats->overdueInterruptChecks.loadRelaxed(), 1);
    stage->close();
}
}  // namespace mongo::sbe
