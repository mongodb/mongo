// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/exec/sbe/expressions/expression.h"
#include "mongo/db/exec/sbe/sbe_plan_stage_test.h"
#include "mongo/db/exec/sbe/sbe_unittest_assert.h"
#include "mongo/db/exec/sbe/stages/sort.h"
#include "mongo/db/exec/sbe/stages/stages.h"
#include "mongo/db/exec/sbe/values/row.h"
#include "mongo/db/exec/sbe/values/slot.h"
#include "mongo/db/exec/sbe/values/value.h"
#include "mongo/db/query/compiler/physical_model/query_solution/stage_types.h"
#include "mongo/db/query/stage_builder/sbe/gen_helpers.h"
#include "mongo/db/shard_role/lock_manager/d_concurrency.h"
#include "mongo/db/shard_role/lock_manager/lock_manager_defs.h"
#include "mongo/db/storage/storage_options.h"
#include "mongo/platform/decimal128.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/scopeguard.h"
#include "mongo/util/str.h"

#include <cstddef>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <boost/filesystem/operations.hpp>

namespace mongo::sbe {

namespace {

class InterruptAtEOFStage final : public PlanStage {
public:
    InterruptAtEOFStage(std::unique_ptr<PlanStage> child, bool cancel)
        : PlanStage("interrupt_at_eof", nullptr, kEmptyPlanNodeId, false), _cancel(cancel) {
        _children.emplace_back(std::move(child));
    }

    std::unique_ptr<PlanStage> clone() const final {
        return std::make_unique<InterruptAtEOFStage>(_children[0]->clone(), _cancel);
    }

    void prepare(CompileCtx& ctx) final {
        _children[0]->prepare(ctx);
    }

    value::SlotAccessor* getAccessor(CompileCtx& ctx, value::SlotId slot) final {
        return _children[0]->getAccessor(ctx, slot);
    }

    void open(bool reOpen) final {
        _children[0]->open(reOpen);
    }

    PlanState getNext() final {
        auto state = _children[0]->getNext();
        if (state == PlanState::IS_EOF) {
            _checksAtEOF = _opCtx->numInterruptChecks();
            if (_cancel) {
                _opCtx->markKilled();
            }
        }
        return trackPlanState(state);
    }

    void close() final {
        trackClose();
        _children[0]->close();
    }

    std::unique_ptr<PlanStageStats> getStats(bool includeDebugInfo) const final {
        auto stats = std::make_unique<PlanStageStats>(_commonStats);
        stats->children.emplace_back(_children[0]->getStats(includeDebugInfo));
        return stats;
    }

    const SpecificStats* getSpecificStats() const final {
        return nullptr;
    }

    void doDebugPrint(std::vector<DebugPrinter::Block>&, DebugPrintInfo&) const final {}

    size_t estimateCompileTimeSize() const final {
        return sizeof(*this) + _children[0]->estimateCompileTimeSize();
    }

    int64_t checksAtEOF() const {
        return _checksAtEOF;
    }

private:
    bool _cancel;
    int64_t _checksAtEOF = 0;
};

/**
 * Emits an array of rows through multiple view-only slots. Saving the stage releases the current
 * row and resets its accessors, mimicking a scan whose current record becomes invalid at a yield.
 * Unlike generateVirtualScanMulti(), this stage does not insert a ProjectStage that preserves
 * projected outputs across saves.
 */
class SaveInvalidatingScanStage final : public PlanStage {
public:
    SaveInvalidatingScanStage(value::SlotVector outSlots,
                              value::TagValueOwned input,
                              bool alignTopKFinalRow = false,
                              boost::filesystem::path spillDir = {})
        : PlanStage("save_invalidating_scan", nullptr, kEmptyPlanNodeId, false),
          _outSlots(std::move(outSlots)),
          _input(std::move(input)),
          _alignTopKFinalRow(alignTopKFinalRow),
          _spillDir(std::move(spillDir)) {
        invariant(value::isArray(_input.tag()));
    }

    std::unique_ptr<PlanStage> clone() const final {
        return std::make_unique<SaveInvalidatingScanStage>(
            _outSlots, _input.copy(), _alignTopKFinalRow, _spillDir);
    }

    static bool spillFileExists(const boost::filesystem::path& spillDir) {
        if (spillDir.empty() || !boost::filesystem::exists(spillDir)) {
            return false;
        }
        for (const auto& entry : boost::filesystem::directory_iterator(spillDir)) {
            if (entry.path().filename().string().starts_with("extsort.")) {
                return true;
            }
        }
        return false;
    }

    void prepare(CompileCtx&) final {
        _accessors.clear();
        for (size_t i = 0; i < _outSlots.size(); ++i) {
            _accessors.emplace_back(std::make_unique<value::ViewOfValueAccessor>());
        }
    }

    value::SlotAccessor* getAccessor(CompileCtx& ctx, value::SlotId slot) final {
        for (size_t i = 0; i < _outSlots.size(); ++i) {
            if (_outSlots[i] == slot) {
                return _accessors[i].get();
            }
        }
        return ctx.getAccessor(slot);
    }

    void open(bool) final {
        _rows.clear();
        for (value::ArrayEnumerator rowEnum(_input.tag(), _input.value()); !rowEnum.atEnd();
             rowEnum.advance()) {
            auto rowView = rowEnum.getViewOfValue();
            Row row;
            if (_outSlots.size() == 1 && !value::isArray(rowView.tag)) {
                row.emplace_back(rowView.copy());
            } else {
                invariant(value::isArray(rowView.tag));
                for (value::ArrayEnumerator valueEnum(rowView.tag, rowView.value);
                     !valueEnum.atEnd();
                     valueEnum.advance()) {
                    row.emplace_back(valueEnum.getViewOfValue().copy());
                }
            }
            invariant(row.size() == _outSlots.size());
            _rows.emplace_back(std::move(row));
        }

        if (_alignTopKFinalRow) {
            invariant(_rows.size() == 4);
            _finalRow = std::move(_rows.back());
            _rows.pop_back();
            _paddingRow = std::move(_rows.back());
            _rows.pop_back();
        }

        _index = 0;
        _exhausted = false;
        _finalRowEmitted = false;
        _sawPaddingYield = false;
        _currentIsFinal = false;
        _paddingRowsAfterYield = 0;
        _releaseCurrent();
        _commonStats.opens++;
    }

    PlanState getNext() final {
        _releaseCurrent();
        _currentIsFinal = false;
        if (_alignTopKFinalRow) {
            return _getNextTopKRow();
        }
        if (_index == _rows.size()) {
            _exhausted = true;
            return trackPlanState(PlanState::IS_EOF);
        }

        return _advance(std::move(_rows[_index]), _index + 1 == _rows.size());
    }

    void close() final {
        trackClose();
        _releaseCurrent();
    }

    std::unique_ptr<PlanStageStats> getStats(bool) const final {
        return std::make_unique<PlanStageStats>(_commonStats);
    }

    const SpecificStats* getSpecificStats() const final {
        return nullptr;
    }

    void doDebugPrint(std::vector<DebugPrinter::Block>&, DebugPrintInfo&) const final {}

    size_t estimateCompileTimeSize() const final {
        return sizeof(*this);
    }

    int64_t numSavesOnLastRowBeforeEOF() const {
        return _numSavesOnLastRowBeforeEOF;
    }

    int64_t numSavesWithSpillFileBeforeEOF() const {
        return _numSavesWithSpillFileBeforeEOF;
    }

protected:
    void doSaveState() final {
        if (_index > 0 && !_exhausted) {
            if (_alignTopKFinalRow && _index > kNumTopKInitialRows && !_currentIsFinal) {
                _sawPaddingYield = true;
            }
            if (_currentIsFinal) {
                ++_numSavesOnLastRowBeforeEOF;
            }
            if (spillFileExists(_spillDir)) {
                ++_numSavesWithSpillFileBeforeEOF;
            }
        }
        _releaseCurrent();
    }

private:
    using Row = std::vector<value::TagValueOwned>;
    static constexpr size_t kNumTopKInitialRows = 2;
    static constexpr size_t kInterruptCheckPeriod = 4096;

    PlanState _advance(Row row, bool isFinal = false) {
        _current = std::move(row);
        _currentIsFinal = isFinal;
        ++_index;
        for (size_t i = 0; i < _current.size(); ++i) {
            _accessors[i]->reset(_current[i].view());
        }
        return trackPlanState(PlanState::ADVANCED);
    }

    static Row _copyRow(const Row& row) {
        Row copy;
        for (const auto& value : row) {
            copy.emplace_back(value.copy());
        }
        return copy;
    }

    PlanState _getNextTopKRow() {
        if (_finalRowEmitted) {
            _exhausted = true;
            return trackPlanState(PlanState::IS_EOF);
        }
        if (_index < kNumTopKInitialRows) {
            return _advance(std::move(_rows[_index]));
        }

        // Each rejected padding row performs one incoming-candidate comparison and no heap work.
        // Once a padding row yields, another 4095 rejected rows put the final accepted candidate's
        // incoming comparison exactly at the next checker boundary, regardless of how many
        // comparisons the initial make_heap used.
        if (_sawPaddingYield && _paddingRowsAfterYield == kInterruptCheckPeriod - 1) {
            _finalRowEmitted = true;
            return _advance(std::move(_finalRow), /*isFinal=*/true);
        }

        // A checker boundary must be reached within the first 4096 padding rows.
        invariant(_sawPaddingYield || _index < kNumTopKInitialRows + kInterruptCheckPeriod);
        if (_sawPaddingYield) {
            ++_paddingRowsAfterYield;
        }
        return _advance(_copyRow(_paddingRow));
    }

    void _releaseCurrent() {
        _current.clear();
        for (auto& accessor : _accessors) {
            accessor->reset();
        }
    }

    const value::SlotVector _outSlots;
    const value::TagValueOwned _input;
    const bool _alignTopKFinalRow;
    const boost::filesystem::path _spillDir;

    std::vector<std::unique_ptr<value::ViewOfValueAccessor>> _accessors;
    std::vector<Row> _rows;
    Row _paddingRow;
    Row _finalRow;
    Row _current;
    size_t _index = 0;
    size_t _paddingRowsAfterYield = 0;
    bool _exhausted = false;
    bool _finalRowEmitted = false;
    bool _sawPaddingYield = false;
    bool _currentIsFinal = false;
    int64_t _numSavesOnLastRowBeforeEOF = 0;
    int64_t _numSavesWithSpillFileBeforeEOF = 0;
};

}  // namespace

class SortStageTest : public PlanStageTestFixture {
protected:
    // Re-create the yield policy after acquiring a global lock. Constructing it while unlocked
    // downgrades it to INTERRUPT_ONLY.
    PlanYieldPolicySBE* makeAutoYieldPolicy() {
        auto&& opCtx = operationContext();
        _sortYieldPolicy =
            PlanYieldPolicySBE::make(opCtx,
                                     PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                     opCtx->getServiceContext()->getFastClockSource(),
                                     0,
                                     Milliseconds::zero());
        return _sortYieldPolicy.get();
    }

    void assertSortFinalizationIsInterruptible(int64_t limit, bool cancel = true) {
        auto input = value::TagValueOwned::fromRaw(value::makeNewArray());
        auto* array = value::getArrayView(input.value());
        for (int i = 16384; i > 0; --i) {
            array->push_back(value::TagValueOwned::fromRaw(value::TypeTags::NumberInt32,
                                                           value::bitcastFrom<int32_t>(i)));
        }
        auto [inputTag, inputVal] = input.releaseToRaw();
        auto [slot, scan] =
            generateVirtualScan(value::TagValueMaybeOwned::fromRaw(true, inputTag, inputVal));
        auto child = std::make_unique<InterruptAtEOFStage>(std::move(scan), cancel);
        auto* childPtr = child.get();
        auto sort =
            makeS<SortStage>(std::move(child),
                             makeSV(slot),
                             std::vector<value::SortDirection>{value::SortDirection::Ascending},
                             value::SlotVector{},
                             limit ? makeE<EConstant>(value::TypeTags::NumberInt64,
                                                      value::bitcastFrom<int64_t>(limit))
                                   : nullptr,
                             16 * 1024 * 1024,
                             false,
                             nullptr,
                             kEmptyPlanNodeId);
        auto ctx = makeCompileCtx();
        ScopeGuard close([&] { sort->close(); });
        if (cancel) {
            // The child marks cancellation only after its final interruptible input call.
            ASSERT_THROWS_CODE(
                prepareTree(ctx.get(), sort.get()), DBException, ErrorCodes::Interrupted);
        } else {
            prepareTree(ctx.get(), sort.get());
            ASSERT_GT(operationContext()->numInterruptChecks() - childPtr->checksAtEOF(), 1);
        }
    }

    static std::pair<value::TagValueOwned, value::TagValueOwned> makeSortData(int32_t numDocs,
                                                                              int64_t limit,
                                                                              bool useHeapKeys) {
        auto makeKey = [useHeapKeys](int32_t i) {
            if (useHeapKeys) {
                return value::TagValueOwned::fromRaw(
                    value::makeNewString(fmt::format("{:05}-heap-backed-sort-key", i)));
            }
            return value::TagValueOwned::fromRaw(value::TypeTags::NumberInt32,
                                                 value::bitcastFrom<int32_t>(i));
        };

        auto input = value::TagValueOwned::fromRaw(value::makeNewArray());
        auto expected = value::TagValueOwned::fromRaw(value::makeNewArray());
        auto* inputArray = value::getArrayView(input.value());
        auto* expectedArray = value::getArrayView(expected.value());
        for (int32_t i = numDocs; i > 0; --i) {
            inputArray->push_back(makeKey(i));
        }
        for (int32_t i = 1; i <= numDocs; ++i) {
            if (limit == 0 || i <= limit) {
                expectedArray->push_back(makeKey(i));
            }
        }
        return {std::move(input), std::move(expected)};
    }

    std::unique_ptr<SortStage> makeYieldingSort(std::unique_ptr<PlanStage> input,
                                                value::SlotVector obs,
                                                value::SlotVector vals,
                                                int64_t limit,
                                                size_t memoryLimit = 16 * 1024 * 1024,
                                                bool allowDiskUse = false) {
        return std::make_unique<SortStage>(
            std::move(input),
            std::move(obs),
            std::vector<value::SortDirection>{value::SortDirection::Ascending},
            std::move(vals),
            limit
                ? makeE<EConstant>(value::TypeTags::NumberInt64, value::bitcastFrom<int64_t>(limit))
                : nullptr,
            memoryLimit,
            allowDiskUse,
            makeAutoYieldPolicy(),
            kEmptyPlanNodeId);
    }

    void assertSortFinalizationYields(int64_t limit, bool useHeapKeys = false) {
        Lock::GlobalLock globalLock(operationContext(), MODE_IS);
        unittest::ServerParameterGuard yieldIterations("internalQueryExecYieldIterations", 1);

        constexpr int32_t kNumDocs = 16384;
        auto [input, expected] = makeSortData(kNumDocs, limit, useHeapKeys);
        auto [slot, scan] = generateVirtualScan(std::move(input));
        auto sort = makeYieldingSort(std::move(scan), makeSV(slot), value::SlotVector{}, limit);
        auto ctx = makeCompileCtx();
        ScopeGuard close([&] { sort->close(); });
        _sortYieldPolicy->registerPlan(sort.get());
        auto resultAccessor = prepareTree(ctx.get(), sort.get(), slot);

        // Finalization happens during open(), before output getNext() calls can yield.
        ASSERT_GT(sort->getCommonStats()->yields, 0);

        auto results = value::TagValueOwned::fromRaw(getAllResults(sort.get(), resultAccessor));
        ASSERT_SBE_VALUE_EQ(results.tag(), results.value(), expected.tag(), expected.value());
    }

    void assertPayloadsSurviveComparisonYields(int64_t limit) {
        Lock::GlobalLock globalLock(operationContext(), MODE_IS);
        unittest::ServerParameterGuard yieldIterations("internalQueryExecYieldIterations", 1);

        // Limit-one's debug sanity checks wrap every candidate comparison, so 4096 candidates after
        // the first put the final incoming comparison on a checker boundary in debug and release.
        // Top-k instead uses adaptive padding in SaveInvalidatingScanStage, avoiding any assumption
        // about the comparison count of std::make_heap.
        auto makeRow = [](int32_t i) {
            auto row = value::TagValueOwned::fromRaw(value::makeNewArray());
            auto* array = value::getArrayView(row.value());
            array->push_back_raw(value::makeNewString(fmt::format("{:05}-sort-key", i)));
            array->push_back_raw(value::makeNewString(
                fmt::format("{:05}-first-payload-{}", i, std::string(128, 'a'))));
            array->push_back_raw(value::makeNewString(
                fmt::format("{:05}-second-payload-{}", i, std::string(128, 'b'))));
            return row;
        };

        auto input = value::TagValueOwned::fromRaw(value::makeNewArray());
        auto expected = value::TagValueOwned::fromRaw(value::makeNewArray());
        auto* inputArray = value::getArrayView(input.value());
        auto* expectedArray = value::getArrayView(expected.value());
        inputArray->push_back(makeRow(2));
        inputArray->push_back(makeRow(3));
        if (limit == 1) {
            for (int32_t i = 4; i <= 4097; ++i) {
                inputArray->push_back(makeRow(i));
            }
        } else {
            inputArray->push_back(makeRow(4));
        }
        inputArray->push_back(makeRow(1));
        for (int32_t i = 1; i <= limit; ++i) {
            expectedArray->push_back(makeRow(i));
        }

        auto slots = generateMultipleSlotIds(3);
        auto scan = std::make_unique<SaveInvalidatingScanStage>(
            slots, std::move(input), /*alignTopKFinalRow=*/limit != 1);
        auto* scanPtr = scan.get();
        auto sort =
            makeYieldingSort(std::move(scan), makeSV(slots[0]), makeSV(slots[1], slots[2]), limit);
        auto ctx = makeCompileCtx();
        ScopeGuard close([&] { sort->close(); });
        _sortYieldPolicy->registerPlan(sort.get());
        auto resultAccessors = prepareTree(ctx.get(), sort.get(), slots);

        // The input itself does not yield. This save is the final row's incoming-candidate
        // comparison, before the sorter owns the key or asks for the payload values.
        ASSERT_EQ(scanPtr->numSavesOnLastRowBeforeEOF(), 1);
        auto results =
            value::TagValueOwned::fromRaw(getAllResultsMulti(sort.get(), resultAccessors));
        ASSERT_SBE_VALUE_EQ(results.tag(), results.value(), expected.tag(), expected.value());
    }

    std::unique_ptr<PlanYieldPolicySBE> _sortYieldPolicy;
};

TEST_F(SortStageTest, FullSortFinalizationIsInterruptible) {
    assertSortFinalizationIsInterruptible(0);
}

TEST_F(SortStageTest, TopKSortFinalizationIsInterruptible) {
    assertSortFinalizationIsInterruptible(8192);
}

TEST_F(SortStageTest, FullSortFinalizationChecksInterruptRepeatedly) {
    assertSortFinalizationIsInterruptible(0, false);
}

TEST_F(SortStageTest, TopKSortFinalizationChecksInterruptRepeatedly) {
    assertSortFinalizationIsInterruptible(8192, false);
}

TEST_F(SortStageTest, FullSortFinalizationYields) {
    assertSortFinalizationYields(0);
}

TEST_F(SortStageTest, TopKSortFinalizationYields) {
    assertSortFinalizationYields(8192, /*useHeapKeys=*/true);
}

TEST_F(SortStageTest, LimitOneSortYields) {
    assertSortFinalizationYields(1, /*useHeapKeys=*/true);
}

TEST_F(SortStageTest, TopKSortPayloadsSurviveComparisonYields) {
    assertPayloadsSurviveComparisonYields(2);
}

TEST_F(SortStageTest, LimitOneSortPayloadsSurviveComparisonYields) {
    assertPayloadsSurviveComparisonYields(1);
}

TEST_F(SortStageTest, SortWithSpillingYields) {
    Lock::GlobalLock globalLock(operationContext(), MODE_IS);
    unittest::ServerParameterGuard yieldIterations("internalQueryExecYieldIterations", 1);
    unittest::ServerParameterGuard iteratorsMemory("maxIteratorsMemoryUsagePercentage", 0.1);

    constexpr int32_t kNumDocs = 32768;
    auto [input, expected] = makeSortData(kNumDocs, 0, /*useHeapKeys=*/false);

    value::FixedSizeRow<1> key;
    key.reset(0, value::TagValueView{value::TypeTags::NumberInt32, value::bitcastFrom<int32_t>(0)});
    value::MaterializedRow values;
    const auto rowMemUsage =
        static_cast<size_t>(key.memUsageForSorter() + values.memUsageForSorter());

    // The iterator reservation leaves about 90% of this budget for row data. The first spill thus
    // contains well over 4096 writes and more than half the input, with ample margin for
    // reservation rounding. There are no subsequent pre-EOF spills whose comparator calls could be
    // mistaken for spill-write activity.
    const size_t memoryLimit = rowMemUsage * (kNumDocs * 3 / 4);

    const auto spillDir = boost::filesystem::path(storageGlobalParams.dbpath) / "_tmp";
    ASSERT_FALSE(SaveInvalidatingScanStage::spillFileExists(spillDir));

    auto slot = generateSlotId();
    auto scan = std::make_unique<SaveInvalidatingScanStage>(
        makeSV(slot), std::move(input), /*alignTopKFinalRow=*/false, spillDir);
    auto* scanPtr = scan.get();
    auto sort = makeYieldingSort(std::move(scan),
                                 makeSV(slot),
                                 value::SlotVector{},
                                 0,
                                 memoryLimit,
                                 /*allowDiskUse=*/true);
    auto ctx = makeCompileCtx();
    ScopeGuard close([&] { sort->close(); });
    _sortYieldPolicy->registerPlan(sort.get());
    auto resultAccessor = prepareTree(ctx.get(), sort.get(), slot);

    const auto* stats = static_cast<const SortStats*>(sort->getSpecificStats());
    ASSERT_GT(stats->spillingStats.getSpills(), 0);
    ASSERT_GT(stats->spillingStats.getSpilledRecords(), 0);

    // The first spill write creates the spill file after the in-memory sort. A pre-EOF save with a
    // spill file present is therefore specifically attributable to spill writing, not comparator or
    // final-sort activity.
    ASSERT_GT(scanPtr->numSavesWithSpillFileBeforeEOF(), 0);

    auto results = value::TagValueOwned::fromRaw(getAllResults(sort.get(), resultAccessor));
    ASSERT_SBE_VALUE_EQ(results.tag(), results.value(), expected.tag(), expected.value());
}

TEST_F(SortStageTest, ForcedSpillDoesNotYieldWhileSaved) {
    Lock::GlobalLock globalLock(operationContext(), MODE_IS);
    unittest::ServerParameterGuard yieldIterations("internalQueryExecYieldIterations", 1);

    constexpr int32_t kNumDocs = 16384;
    auto [input, expected] = makeSortData(kNumDocs, 0, /*useHeapKeys=*/true);
    auto [slot, scan] = generateVirtualScan(std::move(input));
    auto sort = makeYieldingSort(std::move(scan),
                                 makeSV(slot),
                                 value::SlotVector{},
                                 0,
                                 16 * 1024 * 1024,
                                 /*allowDiskUse=*/true);
    auto ctx = makeCompileCtx();
    ScopeGuard close([&] { sort->close(); });
    _sortYieldPolicy->registerPlan(sort.get());
    auto resultAccessor = prepareTree(ctx.get(), sort.get(), slot);

    const auto* stats = static_cast<const SortStats*>(sort->getSpecificStats());
    const auto spilledRecordsBefore = stats->spillingStats.getSpilledRecords();
    sort->saveState();
    const auto yieldsAfterSave = sort->getCommonStats()->yields;
    sort->forceSpill(nullptr);
    ASSERT_EQ(sort->getCommonStats()->yields, yieldsAfterSave);
    ASSERT_GT(stats->spillingStats.getSpilledRecords(), spilledRecordsBefore);
    sort->restoreState();

    auto results = value::TagValueOwned::fromRaw(getAllResults(sort.get(), resultAccessor));
    ASSERT_SBE_VALUE_EQ(results.tag(), results.value(), expected.tag(), expected.value());
}

TEST_F(SortStageTest, SortNumbersTest) {
    value::TagValueOwned input = value::TagValueOwned::fromRaw(stage_builder::makeValue(
        BSON_ARRAY(BSON_ARRAY(12LL << "A") << BSON_ARRAY(2.5 << "B") << BSON_ARRAY(7 << "C")
                                           << BSON_ARRAY(Decimal128(4) << "D"))));

    value::TagValueOwned expected = value::TagValueOwned::fromRaw(stage_builder::makeValue(
        BSON_ARRAY(BSON_ARRAY(2.5 << "B") << BSON_ARRAY(Decimal128(4) << "D")
                                          << BSON_ARRAY(7 << "C") << BSON_ARRAY(12LL << "A"))));

    auto makeStageFn = [](value::SlotVector scanSlots, std::unique_ptr<PlanStage> scanStage) {
        // Create a SortStage that sorts by slot0 in ascending order.
        auto sortStage = makeS<SortStage>(
            std::move(scanStage),
            makeSV(scanSlots[0]),
            std::vector<value::SortDirection>{value::SortDirection::Ascending},
            makeSV(scanSlots[1]),
            /*limit=*/
            makeE<EConstant>(value::TypeTags::NumberInt64, value::bitcastFrom<int64_t>(4)),
            204857600,
            /*allowDiskUse=*/false,
            /*yieldPolicy=*/nullptr,
            kEmptyPlanNodeId);

        return std::make_pair(scanSlots, std::move(sortStage));
    };

    auto [inputTag, inputVal] = input.releaseToRaw();
    auto [expectedTag, expectedVal] = expected.releaseToRaw();
    runTestMulti(2, inputTag, inputVal, expectedTag, expectedVal, makeStageFn);
}

std::pair<std::pair<sbe::value::TypeTags, sbe::value::Value>,
          std::pair<sbe::value::TypeTags, sbe::value::Value>>
makeExpectedAndInputDataForSpillingTest() {
    std::string string512KB(512 * 1024, 'x');
    std::vector<BSONArray> data;
    for (size_t i = 0; i < 26; ++i) {
        std::string suffix;
        suffix.push_back('a' + i);
        data.push_back(BSON_ARRAY((string512KB + suffix) << suffix));
    }

    BSONArrayBuilder expectedBuilder;
    for (const auto& e : data) {
        expectedBuilder.append(e);
    }
    auto expected = stage_builder::makeValue(expectedBuilder.arr());
    value::TagValueOwned expectedOwned =
        value::TagValueOwned::fromRaw(expected.first, expected.second);

    std::reverse(data.begin(), data.end());

    BSONArrayBuilder inputBuilder;
    for (const auto& e : data) {
        inputBuilder.append(e);
    }
    auto input = stage_builder::makeValue(inputBuilder.arr());
    value::TagValueOwned inputOwned = value::TagValueOwned::fromRaw(input.first, input.second);

    expectedOwned.reset();
    inputOwned.reset();
    return {expected, input};
}

TEST_F(SortStageTest, SortStringsWithSpillingTest) {
    auto [expectedRaw, inputRaw] = makeExpectedAndInputDataForSpillingTest();
    value::TagValueOwned expected = value::TagValueOwned::fromRaw(expectedRaw);
    value::TagValueOwned input = value::TagValueOwned::fromRaw(inputRaw);

    auto makeStageFn = [](value::SlotVector scanSlots, std::unique_ptr<PlanStage> scanStage) {
        auto sortStage =
            makeS<SortStage>(std::move(scanStage),
                             makeSV(scanSlots[0]),
                             std::vector<value::SortDirection>{value::SortDirection::Ascending},
                             makeSV(scanSlots[1]),
                             /*limit=*/nullptr,
                             /*memoryLimit=*/10 * 1024 * 1024,
                             /*allowDiskUse=*/true,
                             /*yieldPolicy=*/nullptr,
                             kEmptyPlanNodeId);

        return std::make_pair(scanSlots, std::move(sortStage));
    };

    auto assertStageStats = [](const SpecificStats* stats) {
        const auto* sortStats = dynamic_cast<const SortStats*>(stats);
        ASSERT_NE(sortStats, nullptr);
        ASSERT_EQ(sortStats->spillingStats.getSpills(), 2);
        ASSERT_EQ(sortStats->spillingStats.getSpilledRecords(), 26);
        ASSERT_EQ(sortStats->spillingStats.getSpilledBytes(), 13632138);
        ASSERT_GT(sortStats->spillingStats.getSpilledDataStorageSize(), 0);
        ASSERT_LT(sortStats->spillingStats.getSpilledDataStorageSize(),
                  sortStats->spillingStats.getSpilledBytes());
        ASSERT_GT(sortStats->peakTrackedMemBytes, 0);
    };

    auto [inputTag, inputVal] = input.releaseToRaw();
    auto [expectedTag, expectedVal] = expected.releaseToRaw();
    runTestMulti(
        2, inputTag, inputVal, expectedTag, expectedVal, makeStageFn, false, assertStageStats);
}

TEST_F(SortStageTest, SortStringsWithForceSpillingTest) {
    auto [expectedRaw, inputRaw] = makeExpectedAndInputDataForSpillingTest();
    value::TagValueOwned expected = value::TagValueOwned::fromRaw(expectedRaw);
    value::TagValueOwned input = value::TagValueOwned::fromRaw(inputRaw);

    auto makeStageFn = [](value::SlotVector scanSlots, std::unique_ptr<PlanStage> scanStage) {
        auto sortStage =
            makeS<SortStage>(std::move(scanStage),
                             makeSV(scanSlots[0]),
                             std::vector<value::SortDirection>{value::SortDirection::Ascending},
                             makeSV(scanSlots[1]),
                             /*limit=*/nullptr,
                             /*memoryLimit=*/100 * 1024 * 1024,
                             /*allowDiskUse=*/true,
                             /*yieldPolicy=*/nullptr,
                             kEmptyPlanNodeId);

        return std::make_pair(scanSlots, std::move(sortStage));
    };

    auto assertStageStats = [](const SpecificStats* stats) {
        const auto* sortStats = dynamic_cast<const SortStats*>(stats);
        ASSERT_NE(sortStats, nullptr);
        ASSERT_EQ(sortStats->spillingStats.getSpills(), 1);
        ASSERT_EQ(sortStats->spillingStats.getSpilledRecords(), 23);
        ASSERT_EQ(sortStats->spillingStats.getSpilledBytes(), 12059199);
        ASSERT_GT(sortStats->spillingStats.getSpilledDataStorageSize(), 0);
        ASSERT_LT(sortStats->spillingStats.getSpilledDataStorageSize(),
                  sortStats->spillingStats.getSpilledBytes());
        ASSERT_GT(sortStats->peakTrackedMemBytes, 0);
    };

    auto [inputTag, inputVal] = input.releaseToRaw();
    auto [expectedTag, expectedVal] = expected.releaseToRaw();
    runTestMulti(
        2, inputTag, inputVal, expectedTag, expectedVal, makeStageFn, true, assertStageStats);
}

}  // namespace mongo::sbe
