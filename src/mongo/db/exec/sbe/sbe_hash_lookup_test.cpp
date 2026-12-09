// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

/**
 * This file contains tests for sbe::HashLookupStage.
 */

#include "mongo/db/exec/sbe/expressions/sbe_fn_names.h"
#include "mongo/db/exec/sbe/sbe_hash_lookup_shared_test.h"
#include "mongo/db/exec/sbe/sbe_unittest_assert.h"
#include "mongo/db/exec/sbe/stages/hash_lookup.h"
#include "mongo/db/exec/sbe/stages/lookup_hash_table.h"
#include "mongo/db/operation_context.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/util/tick_source_mock.h"

namespace mongo::sbe {

class HashLookupStageTest : public HashLookupSharedTest {
public:
    void runVariation(const RunVariationParams& params) override {
        auto& stream = params.gctx.outStream();

        // Avoid using 'std::endl' here because it unnecessarily flushes the stream, which can lead
        // to poor performance.
        if (stream.tellp()) {
            stream << '\n';
        }

        stream << "==== VARIATION: " << params.name << " ====\n";
        if (params.collator) {
            stream << "COLLATOR: ";
            value::ValuePrinters::make(stream, printOptions).writeCollatorToStream(params.collator);
            stream << '\n';
        }
        stream << "-- INPUTS:\n";

        // Build a scan for the outer loop.
        auto [outerScanSlots, outerScanStage] = generateVirtualScanMulti(2, params.outer);
        stream << "OUTER ";
        cloneAndEvalStage(stream,
                          {{outerScanSlots[0], "value"}, {outerScanSlots[1], "key"}},
                          outerScanStage.get());
        stream << '\n';

        // Build a scan for the inner loop.
        auto [innerScanSlots, innerScanStage] = generateVirtualScanMulti(2, params.inner);
        stream << "INNER ";
        cloneAndEvalStage(stream,
                          {{innerScanSlots[0], "value"}, {innerScanSlots[1], "key"}},
                          innerScanStage.get());
        stream << '\n';

        // Prepare and eval stage.
        auto ctx = makeCompileCtx();

        value::ViewOfValueAccessor collatorAccessor;
        boost::optional<value::SlotId> collatorSlot;

        if (params.collator) {
            // Setup collator and insert it into the ctx.
            collatorSlot = generateSlotId();
            ctx->pushCorrelated(collatorSlot.value(), &collatorAccessor);
            collatorAccessor.reset(value::TypeTags::collator,
                                   value::bitcastFrom<CollatorInterface*>(params.collator));
        }

        // Build and prepare for execution loop join of the two scan stages.
        value::SlotId lookupStageOutputSlot = generateSlotId();
        SlotExprPair agg =
            std::make_pair(lookupStageOutputSlot,
                           makeFunction(EFn::kAddToArray, makeE<EVariable>(innerScanSlots[0])));
        auto lookupStage = makeS<HashLookupStage>(std::move(outerScanStage),
                                                  std::move(innerScanStage),
                                                  outerScanSlots[1],
                                                  innerScanSlots[1],
                                                  innerScanSlots[0],
                                                  std::move(agg),
                                                  collatorSlot,
                                                  kEmptyPlanNodeId);

        StageResultsPrinters::SlotNames slotNames;
        slotNames.reserve(2);
        if (params.outerKeyOnly) {
            slotNames.emplace_back(outerScanSlots[1], "outer_key");
        } else {
            slotNames.emplace_back(outerScanSlots[0], "outer");
        }
        slotNames.emplace_back(lookupStageOutputSlot, "inner_agg");

        prepareAndEvalStageWithReopen(
            ctx.get(), stream, slotNames, lookupStage.get(), params.expectMemUse);
    }  // runVariation
};  // class HashLookupStageTest

class HashLookupSpillDelinquencyTest : public HashLookupStageTest {
public:
    Options makeServiceContextOptions() override {
        return HashLookupStageTest::makeServiceContextOptions().useMockTickSource(true);
    }

    size_t bufferCapacity(const LookupHashTable& table) const {
        return table._buffer.capacity();
    }
};

TEST_F(HashLookupSpillDelinquencyTest, ForceSpillReleasesCapacityAfterResetForReopen) {
    LookupHashTable table;
    table.doAttachToOperationContext(operationContext());
    table.open();
    value::FixedSizeRow<1> row{1};
    row.reset(0,
              value::TagValueOwned::fromRaw(value::TypeTags::NumberInt32,
                                            value::bitcastFrom<int32_t>(42)));
    table.bufferValueOrSpill(row);
    table.reset(false);
    ASSERT_GT(bufferCapacity(table), 0);
    table.open();

    table.forceSpill();

    ASSERT_EQ(bufferCapacity(table), 0);
    table.reset(true);
}

TEST_F(HashLookupSpillDelinquencyTest, ForceSpillBufferClearExcludesOnlyDestruction) {
    unittest::ServerParameterGuard interval("overdueInterruptCheckIntervalMillis", 10);
    LookupHashTable table;
    auto* opCtx = operationContext();
    table.doAttachToOperationContext(opCtx);
    table.open();
    value::OwnedValueAccessor key;
    key.reset(value::TypeTags::NumberInt32, value::bitcastFrom<int32_t>(42));
    value::FixedSizeRow<1> row{1};
    row.reset(0, key.getCopyOfValue());
    auto idx = table.bufferValueOrSpill(row);
    ASSERT_EQ(idx, 0);

    auto* ticks = static_cast<TickSourceMock<>*>(getServiceContext()->getTickSource());
    opCtx->trackOverdueInterruptChecks(ticks->getTicks());
    const auto* stats = opCtx->overdueInterruptCheckStats();
    ticks->advance(Milliseconds{20});
    ticks->setAdvanceOnRead(Milliseconds{5});
    table.forceSpill();
    ASSERT_EQ(table.getHashLookupStats()->spillingBuffStats.getSpilledRecords(), 1);
    ASSERT_EQ(table.getHashLookupStats()->spillingHtStats.getSpilledRecords(), 0);
    ASSERT_EQ(table.getMemUsage(), 0);
    ASSERT_EQ(stats->overdueInterruptChecks.loadRelaxed(), 1);
    ASSERT_EQ(stats->overdueAccumulator.loadRelaxed(), Milliseconds{10});
    ASSERT_EQ(stats->interruptCheckWindowStartTime, ticks->getTicks() - 5);
    ticks->setAdvanceOnRead(Milliseconds{0});
    std::ignore = opCtx->checkForInterruptNoAssert();
    ASSERT_EQ(stats->overdueInterruptChecks.loadRelaxed(), 1);
    table.reset(true);
}

TEST_F(HashLookupSpillDelinquencyTest, ForceSpillDoesNotExemptWritesBeforeBufferClear) {
    LookupHashTable table;
    auto* opCtx = operationContext();
    table.doAttachToOperationContext(opCtx);
    table.open();
    value::OwnedValueAccessor key;
    key.reset(value::TypeTags::NumberInt32, value::bitcastFrom<int32_t>(42));
    value::FixedSizeRow<1> row{1};
    row.reset(0, key.getCopyOfValue());
    auto idx = table.bufferValueOrSpill(row);
    table.addHashTableEntry(&key, idx);

    opCtx->markKilled(ErrorCodes::Interrupted);
    ASSERT_THROWS_CODE(table.forceSpill(), DBException, ErrorCodes::Interrupted);
    ASSERT_EQ(table.getHashLookupStats()->spillingBuffStats.getSpilledRecords(), 0);
    ASSERT_EQ(table.getHashLookupStats()->spillingHtStats.getSpilledRecords(), 0);
    ASSERT_GT(table.getMemUsage(), 0);
    table.reset(true);
}

TEST_F(HashLookupSpillDelinquencyTest, ForceSpillHashTableClearExcludesOnlyDestruction) {
    unittest::ServerParameterGuard interval("overdueInterruptCheckIntervalMillis", 10);
    LookupHashTable table;
    auto* opCtx = operationContext();
    table.doAttachToOperationContext(opCtx);
    table.open();
    value::OwnedValueAccessor key;
    key.reset(value::TypeTags::NumberInt32, value::bitcastFrom<int32_t>(42));
    table.addHashTableEntry(&key, 0);

    auto* ticks = static_cast<TickSourceMock<>*>(getServiceContext()->getTickSource());
    opCtx->trackOverdueInterruptChecks(ticks->getTicks());
    const auto* stats = opCtx->overdueInterruptCheckStats();
    ticks->advance(Milliseconds{20});
    ticks->setAdvanceOnRead(Milliseconds{5});
    table.forceSpill();
    ASSERT_EQ(stats->overdueInterruptChecks.loadRelaxed(), 1);
    ASSERT_EQ(stats->overdueAccumulator.loadRelaxed(), Milliseconds{10});
    ASSERT_EQ(stats->interruptCheckWindowStartTime, ticks->getTicks() - 5);
    ticks->setAdvanceOnRead(Milliseconds{0});
    ASSERT_EQ(table.getHashLookupStats()->spillingHtStats.getSpilledRecords(), 1);
    ASSERT_EQ(table.getMemUsage(), 0);
    std::ignore = opCtx->checkForInterruptNoAssert();
    ASSERT_EQ(stats->overdueInterruptChecks.loadRelaxed(), 1);
    table.reset(true);
}

// A short 'bsonString' key is stored as a 'StringSmall', which has a smaller size estimate.
// Evicting it must release exactly what was charged on insertion.
TEST_F(HashLookupSpillDelinquencyTest, EvictingShortBsonStringKeyReleasesAllMemory) {
    // The third index pushes the table over the limit and evicts the key.
    unittest::ServerParameterGuard maxMemoryLimit(
        "internalQuerySlotBasedExecutionHashLookupApproxMemoryUseInBytesBeforeSpill",
        static_cast<long long>(20));

    LookupHashTable table;
    table.doAttachToOperationContext(operationContext());
    table.open();

    // BSON string: int32 length (with the terminator), characters, null terminator.
    const char bsonStr[] = {4, 0, 0, 0, 'a', 'b', 'c', 0};
    value::ViewOfValueAccessor key;
    key.reset(value::TypeTags::bsonString, value::bitcastFrom<const char*>(bsonStr));

    table.addHashTableEntry(&key, 0);
    ASSERT_GT(table.getMemUsage(), 0);
    ASSERT_EQ(table.getHashLookupStats()->spillingHtStats.getSpilledRecords(), 0);

    table.addHashTableEntry(&key, 1);
    ASSERT_EQ(table.getHashLookupStats()->spillingHtStats.getSpilledRecords(), 0);

    table.addHashTableEntry(&key, 2);
    ASSERT_EQ(table.getHashLookupStats()->spillingHtStats.getSpilledRecords(), 1);
    ASSERT_EQ(table.getMemUsage(), 0);
    const auto [full, unique] = table.getMemUsageFigures();
    ASSERT_EQ(full, 0);
    ASSERT_EQ(unique, 0);
    table.reset(true);
}

TEST_F(HashLookupStageTest, BasicTests) {
    unittest::GoldenTestContext gctx(&goldenTestConfigSbe);

    runVariation({.gctx = gctx,
                  .name = "simple scalar key",
                  .outer = BSONArray(fromjson(R"""([
                    [{_id: 1}, 1],
                    [{_id: 2}, 2],
                    [{_id: 3}, 2],
                    [{_id: 4}, 7]
                 ])""")),
                  .inner = BSONArray(fromjson(R"""([
                    [{_id: 11}, 1],
                    [{_id: 12}, 2],
                    [{_id: 13}, 2],
                    [{_id: 14}, 7]
                 ])"""))});

    runVariation({.gctx = gctx,
                  .name = "no matches",
                  .outer = BSONArray(fromjson(R"""([
                  [{_id: 1}, 1],
                  [{_id: 2}, 4]
               ])""")),
                  .inner = BSONArray(fromjson(R"""([
                  [{_id: 11}, 2],
                  [{_id: 12}, 3]
               ])"""))});

    runVariation({.gctx = gctx,
                  .name = "simple array key",
                  .outer = BSONArray(fromjson(R"""([
                  [{_id: 1}, 1],
                  [{_id: 2}, [2, 3]],
                  [{_id: 3}, [2, 4]],
                  [{_id: 4}, []]
               ])""")),
                  .inner = BSONArray(fromjson(R"""([
                  [{_id: 11}, 2],
                  [{_id: 12}, 4],
                  [{_id: 13}, [1, 2, 3]],
                  [{_id: 14}, []]
               ])"""))});

    runVariation({.gctx = gctx,
                  .name = "nested array key",
                  .outer = BSONArray(fromjson(R"""([
                [{_id: 1}, 1],
                [{_id: 2}, 2],
                [{_id: 3}, 3],
                [{_id: 4}, [1]],
                [{_id: 5}, [3]],
                [{_id: 6}, [[3]]],
                [{_id: 7}, [2, [3]]]
             ])""")),
                  .inner = BSONArray(fromjson(R"""([
                [{_id: 11}, 1],
                [{_id: 12}, 2],
                [{_id: 13}, 3],
                [{_id: 14}, [1]],
                [{_id: 15}, [3]],
                [{_id: 16}, [[3]]],
                [{_id: 17}, [2, [3]]]
             ])"""))});

    runVariation({.gctx = gctx,
                  .name = "nested object key",
                  .outer = BSONArray(fromjson(R"""([
                [{_id: 1}, {a: 1}],
                [{_id: 2}, {b: 1}],
                [{_id: 3}, {a: 1, b: 1}],
                [{_id: 4}, {b: 1, a: 1}],
                [{_id: 5}, [{a: 1}]],
                [{_id: 6}, [{a: 1}, {b: 1}]],
                [{_id: 7}, [{a: 1, b: 1}]],
                [{_id: 8}, [{b: 1, a: 1}]]
             ])""")),
                  .inner = BSONArray(fromjson(R"""([
                [{_id: 11}, {a: 1}],
                [{_id: 12}, {b: 1}],
                [{_id: 13}, {a: 1, b: 1}],
                [{_id: 14}, {b: 1, a: 1}],
                [{_id: 15}, [{a: 1}]],
                [{_id: 16}, [{a: 1}, {b: 1}]],
                [{_id: 17}, [{a: 1, b: 1}]],
                [{_id: 18}, [{b: 1, a: 1}]]
             ])"""))});


    runVariation({.gctx = gctx,
                  .name = "mixed key",
                  .outer = BSONArray(fromjson(R"""([
              [{_id: 1}, null],
              [{_id: 2}, 1],
              [{_id: 3}, "abc"],
              [{_id: 4}, NumberDecimal("1")],
              [{_id: 5}, [1]],
              [{_id: 6}, ["abc"]],
              [{_id: 7}, [null]],
              [{_id: 8}, [null, "1", "abc", NumberDecimal("1")]],
              [{_id: 9}, [{x:1, y: "abc"}]]
           ])""")),
                  .inner = BSONArray(fromjson(R"""([
              [{_id: 11}, null],
              [{_id: 12}, 1],
              [{_id: 13}, "abc"],
              [{_id: 14}, NumberDecimal("1")],
              [{_id: 15}, [1]],
              [{_id: 16}, ["abc"]],
              [{_id: 17}, [null]],
              [{_id: 18}, [null, "1", "abc", NumberDecimal("1")]],
              [{_id: 19}, [{x:1, y: "abc"}]]
           ])"""))});

    auto toLowerCollator =
        std::make_unique<CollatorInterfaceMock>(CollatorInterfaceMock::MockType::kToLowerString);

    runVariation({.gctx = gctx,
                  .name = "with toLower collator",
                  .outer = BSONArray(fromjson(R"""([
              [{_id: 1}, null],
              [{_id: 2}, "abc"],
              [{_id: 3}, "ABC"],
              [{_id: 4}, "Abc"],
              [{_id: 5}, "def"]
           ])""")),
                  .inner = BSONArray(fromjson(R"""([
              [{_id: 11}, null],
              [{_id: 12}, "abc"],
              [{_id: 13}, "ABC"],
              [{_id: 14}, "Abc"],
              [{_id: 15}, "def"]
           ])""")),
                  .collator = toLowerCollator.get()});

    runVariation({.gctx = gctx,
                  .name = "empty",
                  .outer = BSONArray(fromjson(R"""([
           ])""")),
                  .inner = BSONArray(fromjson(R"""([
           ])""")),
                  .expectMemUse = false /*expectMemUse*/});

    runVariation({.gctx = gctx,
                  .name = "empty outer",
                  .outer = BSONArray(fromjson(R"""([
           ])""")),
                  .inner = BSONArray(fromjson(R"""([
                [{_id: 11}, 2],
                [{_id: 12}, 3]
           ])"""))});

    // We don't expect a memory footprint to be recorded because the hash table never needs to be
    // constructed-- there are no "inner" side documents.
    runVariation({.gctx = gctx,
                  .name = "empty inner",
                  .outer = BSONArray(fromjson(R"""([
              [{_id: 1}, 1],
              [{_id: 2}, 2]
         ])""")),
                  .inner = BSONArray(fromjson(R"""([
         ])""")),
                  .expectMemUse = false});
}

TEST_F(HashLookupStageTest, ForceSpillTest) {

    const BSONArray outer{fromjson(R"""([
      [{_id: 1}, 1],
      [{_id: 2}, 2],
      [{_id: 3}, 2],
      [{_id: 4}, 7]
   ])""")};
    const BSONArray inner{fromjson(R"""([
      [{_id: 11}, 1],
      [{_id: 12}, 2],
      [{_id: 13}, 7],
      [{_id: 14}, 2]
   ])""")};

    // Build a scan for the outer loop.
    auto [outerScanSlots, outerScanStage] = generateVirtualScanMulti(2, outer);
    // Build a scan for the inner loop.
    auto [innerScanSlots, innerScanStage] = generateVirtualScanMulti(2, inner);

    auto ctx = makeCompileCtx();

    auto collatorSlot = generateSlotId();
    // Setup collator and insert it into the ctx.
    auto collator =
        std::make_unique<CollatorInterfaceMock>(CollatorInterfaceMock::MockType::kAlwaysEqual);
    value::OwnedValueAccessor collatorAccessor;
    ctx->pushCorrelated(collatorSlot, &collatorAccessor);
    collatorAccessor.reset(value::TypeTags::collator,
                           value::bitcastFrom<CollatorInterface*>(collator.release()));

    // Build and prepare for execution loop join of the two scan stages.
    value::SlotId lookupStageOutputSlot = generateSlotId();
    SlotExprPair agg = std::make_pair(
        lookupStageOutputSlot, makeFunction(EFn::kAddToArray, makeE<EVariable>(innerScanSlots[0])));
    auto lookupStage = makeS<HashLookupStage>(std::move(outerScanStage),
                                              std::move(innerScanStage),
                                              outerScanSlots[1],
                                              innerScanSlots[1],
                                              innerScanSlots[0],
                                              std::move(agg),
                                              collatorSlot,
                                              kEmptyPlanNodeId);

    value::SlotVector lookupSlots;
    lookupSlots.reserve(2);
    lookupSlots.push_back(outerScanSlots[0]);
    lookupSlots.push_back(lookupStageOutputSlot);
    auto resultAccessors = prepareTree(ctx.get(), lookupStage.get(), lookupSlots);

    std::vector<std::vector<std::pair<value::TypeTags, value::Value>>> expectedResults;
    std::vector<value::TagValueOwned> flatValues;
    while (lookupStage->getNext() == PlanState::ADVANCED) {
        std::vector<std::pair<value::TypeTags, value::Value>> results{};
        results.reserve(resultAccessors.size());
        for (size_t i = 0; i < resultAccessors.size(); ++i) {
            flatValues.emplace_back(resultAccessors[i]->getCopyOfValue());
            results.emplace_back(flatValues.back().view());
        }
        expectedResults.emplace_back(std::move(results));
    }

    // Close the stage and execute again with spilling.
    lookupStage->close();

    lookupStage->open(false);
    int idx = 0;
    while (lookupStage->getNext() == PlanState::ADVANCED) {
        for (size_t i = 0; i < resultAccessors.size(); ++i) {
            const auto [resTag, resValue] = resultAccessors[i]->getViewOfValue();
            const auto [expectedTag, expectedValue] = expectedResults[idx][i];

            ASSERT_SBE_VALUE_EQ(expectedTag, expectedValue, resTag, resValue);
        }

        if (idx == 1) {
            // Make sure it has not spilled already.
            auto* stats = static_cast<const HashLookupStats*>(lookupStage->getSpecificStats());
            auto totalSpillingStats = stats->getTotalSpillingStats();
            ASSERT_FALSE(stats->usedDisk);
            ASSERT_EQ(0, totalSpillingStats.getSpills());
            ASSERT_EQ(0, totalSpillingStats.getSpilledRecords());
            ASSERT_GT(lookupStage->getMemoryTracker()->inUseTrackedMemoryBytes(), 0);
            ASSERT_GT(stats->peakTrackedMemBytes, 0);

            // Get ready to yield.
            lookupStage->saveState();

            // Force spill.
            lookupStage->forceSpill(/*yieldPolicy=*/nullptr);

            // Check stats to make sure it spilled
            stats = static_cast<const HashLookupStats*>(lookupStage->getSpecificStats());
            totalSpillingStats = stats->getTotalSpillingStats();
            ASSERT_TRUE(stats->usedDisk);
            ASSERT_EQ(7, totalSpillingStats.getSpills());
            ASSERT_EQ(7, totalSpillingStats.getSpilledRecords());
            ASSERT_EQ(0, lookupStage->getMemoryTracker()->inUseTrackedMemoryBytes());
            ASSERT_GT(stats->peakTrackedMemBytes, 0);

            // Get ready to retrieve more records.
            lookupStage->restoreState();
        }
        ++idx;
    }

    lookupStage->close();
}

TEST_F(HashLookupStageTest, DuplicateDocumentKeyCausesSpillTest) {
    constexpr size_t kDupCount = 16;
    const BSONObj kKey = BSON("k" << 1);

    // Set the memory limit so that the initial key fits into memory, but adding more duplicates
    // push memory over the limit.
    unittest::ServerParameterGuard maxMemoryLimit(
        "internalQuerySlotBasedExecutionHashLookupApproxMemoryUseInBytesBeforeSpill",
        static_cast<long long>(kKey.objsize() + 8 * kDupCount / 2));

    BSONArrayBuilder innerJoin;
    BSONArrayBuilder lookupOutputBuilder;
    for (size_t i = 0; i < kDupCount; ++i) {
        BSONObj obj = BSON("_id" << static_cast<long long>(i));
        innerJoin.append(BSON_ARRAY(obj << kKey));
        lookupOutputBuilder.append(obj);
    }
    BSONArray lookupOutput = lookupOutputBuilder.arr();
    BSONObj lookupInput = BSON("_id" << 1);

    auto [innerScanSlots, innerScanStage] = generateVirtualScanMulti(2, innerJoin.arr());
    auto [outerScanSlots, outerScanStage] =
        generateVirtualScanMulti(2, BSON_ARRAY(BSON_ARRAY(lookupInput << kKey)));

    auto ctx = makeCompileCtx();

    value::SlotId lookupStageOutputSlot = generateSlotId();
    SlotExprPair agg = std::make_pair(
        lookupStageOutputSlot, makeFunction(EFn::kAddToArray, makeE<EVariable>(innerScanSlots[0])));
    auto lookupStage = makeS<HashLookupStage>(std::move(outerScanStage),
                                              std::move(innerScanStage),
                                              outerScanSlots[1],
                                              innerScanSlots[1],
                                              innerScanSlots[0],
                                              std::move(agg),
                                              boost::none,
                                              kEmptyPlanNodeId);

    value::SlotVector lookupSlots;
    lookupSlots.reserve(2);
    lookupSlots.push_back(outerScanSlots[0]);
    lookupSlots.push_back(lookupStageOutputSlot);
    auto resultAccessors = prepareTree(ctx.get(), lookupStage.get(), lookupSlots);

    std::vector<std::vector<value::TagValueOwned>> actualResults;
    while (lookupStage->getNext() == PlanState::ADVANCED) {
        std::vector<value::TagValueOwned> results;
        results.reserve(resultAccessors.size());
        for (size_t i = 0; i < resultAccessors.size(); ++i) {
            results.emplace_back(resultAccessors[i]->getCopyOfValue());
        }
        actualResults.emplace_back(std::move(results));
    }

    lookupStage->close();

    ASSERT_EQ(actualResults.size(), 1);
    ASSERT_EQ(actualResults[0].size(), 2);
    ASSERT_SBE_VALUE_EQ(actualResults[0][0].tag(),
                        actualResults[0][0].value(),
                        value::TypeTags::bsonObject,
                        value::bitcastFrom<const char*>(lookupInput.objdata()));
    ASSERT_SBE_VALUE_EQ(actualResults[0][1].tag(),
                        actualResults[0][1].value(),
                        value::TypeTags::bsonArray,
                        value::bitcastFrom<const char*>(lookupOutput.objdata()));
}

TEST_F(HashLookupStageTest, SpillLargeStringWithCollationTest) {
    constexpr size_t kStringLength = 64;
    constexpr size_t kStringCount = 26;

    unittest::ServerParameterGuard maxMemoryLimit(
        "internalQuerySlotBasedExecutionHashLookupApproxMemoryUseInBytesBeforeSpill",
        static_cast<long long>(kStringCount * kStringLength / 2));

    std::vector<std::string> innerKeys;
    std::vector<std::string> outerKeys;
    innerKeys.reserve(kStringCount);
    outerKeys.reserve(kStringCount);
    for (size_t i = 0; i < kStringCount; ++i) {
        const std::array<char, 2> chars{static_cast<char>('a' + i), static_cast<char>('A' + i)};
        std::string inner, outer;
        inner.reserve(kStringLength);
        outer.reserve(kStringLength);
        for (size_t j = 0; j < kStringLength; ++j) {
            inner.push_back(chars[j % 2]);
            outer.push_back(chars[1 - j % 2]);
        }
        innerKeys.push_back(std::move(inner));
        outerKeys.push_back(std::move(outer));
    }

    BSONArrayBuilder innerJoin;
    BSONArrayBuilder outerJoin;
    for (size_t i = 0; i < kStringCount; ++i) {
        BSONObj obj = BSON("_id" << static_cast<long long>(i));
        innerJoin.append(BSON_ARRAY(obj << innerKeys[i]));
        outerJoin.append(BSON_ARRAY(obj << outerKeys[i]));
    }

    auto [innerScanSlots, innerScanStage] = generateVirtualScanMulti(2, innerJoin.arr());
    auto [outerScanSlots, outerScanStage] = generateVirtualScanMulti(2, outerJoin.arr());

    auto ctx = makeCompileCtx();

    auto collatorSlot = generateSlotId();
    auto collator =
        std::make_unique<CollatorInterfaceMock>(CollatorInterfaceMock::MockType::kToLowerString);
    value::OwnedValueAccessor collatorAccessor;
    ctx->pushCorrelated(collatorSlot, &collatorAccessor);
    collatorAccessor.reset(value::TypeTags::collator,
                           value::bitcastFrom<CollatorInterface*>(collator.release()));

    value::SlotId lookupStageOutputSlot = generateSlotId();
    SlotExprPair agg = std::make_pair(
        lookupStageOutputSlot, makeFunction(EFn::kAddToArray, makeE<EVariable>(innerScanSlots[0])));
    auto lookupStage = makeS<HashLookupStage>(std::move(outerScanStage),
                                              std::move(innerScanStage),
                                              outerScanSlots[1],
                                              innerScanSlots[1],
                                              innerScanSlots[0],
                                              std::move(agg),
                                              collatorSlot,
                                              kEmptyPlanNodeId);

    value::SlotVector lookupSlots;
    lookupSlots.reserve(2);
    lookupSlots.push_back(outerScanSlots[0]);
    lookupSlots.push_back(lookupStageOutputSlot);
    auto resultAccessors = prepareTree(ctx.get(), lookupStage.get(), lookupSlots);

    std::vector<std::vector<std::pair<value::TypeTags, value::Value>>> actualResultView;
    std::vector<value::TagValueOwned> ownedValues;
    while (lookupStage->getNext() == PlanState::ADVANCED) {
        std::vector<std::pair<value::TypeTags, value::Value>> results{};
        results.reserve(resultAccessors.size());
        for (size_t i = 0; i < resultAccessors.size(); ++i) {
            ownedValues.emplace_back(resultAccessors[i]->getCopyOfValue());
            results.emplace_back(ownedValues.back().view());
        }
        actualResultView.emplace_back(std::move(results));
    }

    lookupStage->close();

    ASSERT_EQ(actualResultView.size(), kStringCount);
    for (size_t i = 0; i < kStringCount; ++i) {
        const auto& result = actualResultView[i];
        ASSERT_EQ(result.size(), 2);
        const BSONObj input = BSON("_id" << static_cast<long long>(i));
        ASSERT_SBE_VALUE_EQ(result[0].first,
                            result[0].second,
                            value::TypeTags::bsonObject,
                            value::bitcastFrom<const char*>(input.objdata()));
        const BSONArray output = BSON_ARRAY(input);
        ASSERT_SBE_VALUE_EQ(result[1].first,
                            result[1].second,
                            value::TypeTags::bsonArray,
                            value::bitcastFrom<const char*>(output.objdata()));
    }
}

}  // namespace mongo::sbe
