// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

/**
 * This file contains a unittest framework for testing sbe::PlanStages.
 */

#pragma once

#include "mongo/db/exec/sbe/expressions/expression.h"
#include "mongo/db/exec/sbe/expressions/sbe_fn_names.h"
#include "mongo/db/exec/sbe/stages/stages.h"
#include "mongo/db/exec/sbe/values/slot.h"
#include "mongo/db/exec/sbe/values/value.h"
#include "mongo/db/query/multiple_collection_accessor.h"
#include "mongo/db/query/stage_builder/sbe/builder_data.h"
#include "mongo/db/query/stage_builder/sbe/gen_helpers.h"
#include "mongo/db/shard_role/shard_catalog/catalog_test_fixture.h"
#include "mongo/util/modules.h"

#include <concepts>
#include <cstdint>
#include <functional>
#include <memory>
#include <string_view>
#include <utility>
#include <vector>
// IWYU pragma: no_include "boost/container/detail/std_fwd.hpp"

namespace mongo::sbe {

inline auto makeInt32Constant(int32_t num) {
    auto val = sbe::value::bitcastFrom<int32_t>(num);
    return sbe::makeE<sbe::EConstant>(sbe::value::TypeTags::NumberInt32, val);
}

inline auto makeBoolConstant(bool boolVal) {
    auto val = sbe::value::bitcastFrom<bool>(boolVal);
    return sbe::makeE<sbe::EConstant>(sbe::value::TypeTags::Boolean, val);
}

inline auto makeStringConstant(std::string_view value) {
    auto [tag, val] = value::makeNewString(value);
    return sbe::makeE<sbe::EConstant>(tag, val);
}

inline auto makeConstant(sbe::value::TypeTags tag, sbe::value::Value val) {
    return sbe::makeE<sbe::EConstant>(tag, val);
}

inline std::unique_ptr<sbe::EExpression> makeFunction(sbe::EFn fn, sbe::EExpression::Vector args) {
    return sbe::makeE<sbe::EFunction>(fn, std::move(args));
}

template <typename... Args>
inline std::unique_ptr<sbe::EExpression> makeFunction(sbe::EFn fn, Args&&... args) {
    return sbe::makeE<sbe::EFunction>(fn, sbe::makeEs(std::forward<Args>(args)...));
}

inline std::unique_ptr<sbe::EExpression> makeVariable(sbe::value::SlotId slotId) {
    return sbe::makeE<sbe::EVariable>(slotId);
}

inline std::unique_ptr<sbe::EExpression> makeVariable(sbe::FrameId frameId,
                                                      sbe::value::SlotId slotId) {
    return sbe::makeE<sbe::EVariable>(frameId, slotId);
}

template <typename T>
using MakeStageFn = std::function<std::pair<T, std::unique_ptr<PlanStage>>(
    T scanSlots, std::unique_ptr<PlanStage> scanStage)>;

template <typename T>
using MakeStageWithEnvFn = std::function<std::pair<T, std::unique_ptr<PlanStage>>(
    T scanSlots, std::unique_ptr<PlanStage> scanStage, stage_builder::Environment& env)>;

using AssertStageStatsFn = std::function<void(const SpecificStats*)>;

class TrackingInterruptOnlyYieldPolicy final : public PlanYieldPolicy {
public:
    explicit TrackingInterruptOnlyYieldPolicy(OperationContext* opCtx)
        : PlanYieldPolicy(opCtx,
                          YieldPolicy::INTERRUPT_ONLY,
                          &opCtx->fastClockSource(),
                          0,
                          Milliseconds::zero(),
                          nullptr) {}

    Status yieldOrInterrupt(OperationContext* opCtx,
                            const std::function<void()>& whileYieldingFn,
                            RestoreContext::RestoreType restoreType,
                            const std::function<void()>& afterSnapshotAbandonFn) override {
        ++numCalls;
        return PlanYieldPolicy::yieldOrInterrupt(
            opCtx, whileYieldingFn, restoreType, afterSnapshotAbandonFn);
    }

    size_t numCalls = 0;

private:
    void saveState(OperationContext*) override {}
    void restoreState(OperationContext*, const Yieldable*, RestoreContext::RestoreType) override {}
};

template <class... ACCUMULATOR>
requires(std::convertible_to<std::decay_t<ACCUMULATOR>, std::unique_ptr<HashAggAccumulator>> && ...)
inline std::vector<std::unique_ptr<HashAggAccumulator>> makeHashAggAccumulatorList(
    ACCUMULATOR&&... contents) {
    std::vector<std::unique_ptr<HashAggAccumulator>> result;
    (result.emplace_back(std::move(contents)), ...);
    return result;
}

/**
 * PlanStageTestFixture is a unittest framework for testing sbe::PlanStages.
 *
 * To facilitate writing unittests for PlanStages, PlanStageTestFixture sets up an OperationContext
 * and offers a number of methods to help unittest writers. From the perspective a unittest writer,
 * the most important methods in the PlanStageTestFixture class are prepareTree(), runTest(), and
 * runTestMulti(). Each unittest should directly call only one of these methods once.
 *
 * For unittests where you need more control and flexibility, calling prepareTree() directly is
 * the way to go. prepareTree() takes a CompileCtx, the root stage of a PlanStage tree and 0 or more
 * SlotIds as parameters. When invoked, prepareTree() calls prepare() on the root stage (passing in
 * the CompileCtx), attaches the OperationContext to the root stage, calls open() on the root stage,
 * and then returns the SlotAccessors corresponding to the specified SlotIds. For a given unittest
 * that calls prepareTree() directly, you can think of the unittest as having two parts: (1) the
 * part before prepareTree(); and (2) the part after prepareTree(). The first part of the test
 * (before prepareTree()) should do whatever is needed to construct the desired PlanStage tree.
 * The second part of the test (after prepareTree()) should drive the execution of the PlanStage
 * tree (by calling getNext() on the root stage one or more times) and verify that the PlanStage
 * tree behaves as expected. During the first part before prepareTree(), it's common to use
 * generateVirtualScan() or generateVirtualScanMulti() which provide an easy way to build a
 * PlanStage subtree that streams out the contents of an SBE array (mimicking a real collection
 * scan).
 *
 * For unittests where you just need to stream the contents of an input array to a PlanStage and
 * compare the values produced against an "expected output" array, runTest() or runTestMulti() are
 * the way to go. For tests where the PlanStage only has 1 input slot and the test only needs to
 * observe 1 output slot, use runTest(). For unittests where the PlanStage has multiple input slots
 * and/or where the test needs to observe multiple output slots, use runTestMulti().
 */
class PlanStageTestFixture : public CatalogTestFixture {
public:
    // SBE plan stages such as HashAgg and Sort may spill to disk, requiring the spill WiredTiger
    // instance.
    Options makeServiceContextOptions() override {
        return CatalogTestFixture::makeServiceContextOptions().enableSpillEngine();
    }

    void setUp() override {
        CatalogTestFixture::setUp();
        auto&& opCtx = operationContext();
        _yieldPolicy = PlanYieldPolicySBE::make(opCtx,
                                                PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                                opCtx->getServiceContext()->getFastClockSource(),
                                                0,
                                                Milliseconds::zero());
        _slotIdGenerator = std::make_unique<value::SlotIdGenerator>();
        _spoolIdGenerator = std::make_unique<value::SpoolIdGenerator>();
    }

    void tearDown() override {
        _spoolIdGenerator = nullptr;
        _slotIdGenerator = nullptr;
        _yieldPolicy = nullptr;
        CatalogTestFixture::tearDown();
    }

    value::SlotId generateSlotId() {
        return _slotIdGenerator->generate();
    }

    value::SlotVector generateMultipleSlotIds(int numSlots) {
        return _slotIdGenerator->generateMultiple(numSlots);
    }

    SpoolId generateSpoolId() {
        return _spoolIdGenerator->generate();
    }

    PlanYieldPolicySBE* getYieldPolicy() const {
        return _yieldPolicy.get();
    }

    // Re-create the yield policy after acquiring a global lock. Constructing it while unlocked
    // downgrades it to INTERRUPT_ONLY.
    void resetYieldPolicy() {
        auto&& opCtx = operationContext();
        _yieldPolicy = PlanYieldPolicySBE::make(opCtx,
                                                PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                                opCtx->getServiceContext()->getFastClockSource(),
                                                0,
                                                Milliseconds::zero());
    }

    /**
     * Makes a new CompileCtx suitable for preparing an sbe::PlanStage tree.
     */
    std::unique_ptr<CompileCtx> makeCompileCtx(
        std::unique_ptr<RuntimeEnvironment> env = std::make_unique<RuntimeEnvironment>()) {
        return std::make_unique<CompileCtx>(std::move(env));
    }

    /**
     * Compare two SBE values for equality.
     */
    static bool valueEquals(value::TypeTags lhsTag,
                            value::Value lhsVal,
                            value::TypeTags rhsTag,
                            value::Value rhsVal) {
        auto [cmpTag, cmpVal] = value::compareValue(lhsTag, lhsVal, rhsTag, rhsVal);
        return (cmpTag == value::TypeTags::NumberInt32 && value::bitcastTo<int32_t>(cmpVal) == 0);
    }

    /**
     * This method takes an SBE array and returns an output slot and a unwind/project/limit/coscan
     * subtree that streams out the elements of the array one at a time via the output slot over a
     * series of calls to getNext(), mimicking the output of a collection scan or an index scan.
     *
     * Note that this method assumes ownership of the SBE Array being passed in.
     */
    std::pair<value::SlotId, std::unique_ptr<PlanStage>> generateVirtualScan(
        value::TagValueMaybeOwned arr, PlanNodeId planNodeId = kEmptyPlanNodeId);

    /**
     * This method is similar to generateVirtualScan(), except that the subtree returned outputs to
     * multiple slots instead of a single slot. `numSlots` specifies the number of output slots.
     * `array` is expected to be an array of subarrays. Each subarray is expected to have exactly
     * `numSlots` elements, where the value at index 0 corresponds to output slot 0, the value at
     * index 1 corresponds to output slot 1, and so on. The first subarray supplies the values for
     * the output slots for the first call to getNext(), the second subarray applies the values for
     * the output slots for the second call to getNext(), and so on.
     *
     * Note that this method assumes ownership of the SBE Array being passed in.
     */
    std::pair<value::SlotVector, std::unique_ptr<PlanStage>> generateVirtualScanMulti(
        int32_t numSlots, value::TypeTags arrTag, value::Value arrVal);

    std::pair<value::SlotVector, std::unique_ptr<PlanStage>> generateVirtualScanMulti(
        int32_t numSlots, value::TagValueOwned arr);

    /**
     * Make a mock scan from an BSON array. This method does NOT assume ownership of the BSONArray
     * passed in.
     */
    std::pair<value::SlotId, std::unique_ptr<PlanStage>> generateVirtualScan(
        const BSONArray& array);

    /**
     * Make a mock scan with multiple output slots from an BSON array. This method does NOT assume
     * ownership of the BSONArray passed in.
     */
    std::pair<value::SlotVector, std::unique_ptr<PlanStage>> generateVirtualScanMulti(
        int32_t numSlots, const BSONArray& array);

    /**
     * Sets the MultipleCollectionAccessor to use when calling prepareTree(). prepareTree() routes
     * it through CompileCtx::mca so leaf stages can resolve their CollectionAcquisition during
     * prepare().
     */
    void attachCollectionAcquisition(const MultipleCollectionAccessor& mca) {
        _mca = &mca;
    }

    /**
     * Prepares the tree of PlanStages given by `root`.
     */
    void prepareTree(CompileCtx* ctx, PlanStage* root);

    /**
     * Prepares the tree of PlanStages given by `root` and returns the SlotAccessor* for `slot`.
     */
    value::SlotAccessor* prepareTree(CompileCtx* ctx, PlanStage* root, value::SlotId slot);

    /**
     * Prepares the tree of PlanStages given by `root` and returns the SlotAccessor*'s for
     * the specified slots.
     */
    std::vector<value::SlotAccessor*> prepareTree(CompileCtx* ctx,
                                                  PlanStage* root,
                                                  value::SlotVector slots);

    /**
     * This method repeatedly calls getNext() on the specified PlanStage, stores all the values
     * produced by 'source' into an SBE array, and returns the array. 'source' is a SlotAccessor, or
     * a ResultMaterializer that builds each result like PlanExecutorSBE does.
     *
     * Note that the caller assumes ownership of the SBE array returned.
     */
    template <typename Source>
    std::pair<value::TypeTags, value::Value> getAllResults(PlanStage* stage, Source* source);

    size_t exhaustStage(PlanStage* stage, value::SlotAccessor* accessor);

    /**
     * This method is similar to getAllResults(), except that it supports multiple SlotAccessors.
     * This method returns an array of subarrays. Each subarray contains exactly N elements (where
     * N is the number of output slots) with the value at index 0 corresponding to output slot 0,
     * the value at index 1 corresponding to output slot 1, and so on. The first subarray holds the
     * first values produced by each slot, the second subarray holds the second values produced by
     * each slot, and so on.
     *
     * Note that the caller assumes ownership of the SBE array returned.
     */
    std::pair<value::TypeTags, value::Value> getAllResultsMulti(
        PlanStage* stage, std::vector<value::SlotAccessor*> accessors, bool forceSpill = false);

    /**
     * This method is intended to make it easy to write basic tests. The caller passes in an input
     * array, an array containing the expected output, and a lambda for constructing the PlanStage
     * to be tested. The `makeStage` lambda is passed the input stage and the input slot, and is
     * expected to return a PlanStage and its output slot.
     *
     * This method assumes that the input array should be streamed to the PlanStage via a single
     * slot. Also, for comparing the PlanStage's output to expected output, this method assumes
     * there is only one relevant output slot. For writing basic tests that involve multiple input
     * slots or that involve testing multiple output slots, runTestMulti() should be used instead.
     */
    void runTest(value::TypeTags inputTag,
                 value::Value inputVal,
                 value::TypeTags expectedTag,
                 value::Value expectedVal,
                 const MakeStageFn<value::SlotId>& makeStage);

    void runTest(value::TagValueOwned input,
                 value::TagValueOwned expected,
                 const MakeStageFn<value::SlotId>& makeStage);

    // Same method as above, but requires providing your own expression context.
    std::pair<value::TypeTags, value::Value> runTest(CompileCtx* ctx,
                                                     value::TypeTags inputTag,
                                                     value::Value inputVal,
                                                     const MakeStageFn<value::SlotId>& makeStage);

    // Like the `MakeStageFn` overload above, but passes the RuntimeEnvironment to makeStage so the
    // stage can register slots in it (e.g. when using stage_builder::StageBuilderState).
    std::pair<value::TypeTags, value::Value> runTest(
        value::TypeTags inputTag,
        value::Value inputVal,
        const MakeStageWithEnvFn<value::SlotId>& makeStage);

    std::pair<size_t, std::unique_ptr<PlanStage>> runFast(value::TypeTags inputTag,
                                                          value::Value inputVal,
                                                          auto makeStage) {
        auto cctx = makeCompileCtx();
        auto ctx = cctx.get();
        auto [scanSlot, scanStage] = generateVirtualScan(
            value::TagValueMaybeOwned::fromRaw(false, inputTag, inputVal), kEmptyPlanNodeId);
        auto [outputSlot, stage] = makeStage(
            scanSlot, std::move(scanStage), [&]() { return _slotIdGenerator->generate(); });
        auto resultAccessor = prepareTree(ctx, stage.get(), outputSlot);
        size_t count = exhaustStage(stage.get(), resultAccessor);
        return std::make_pair(count, std::move(stage));
    }

    /**
     * This method is similar to runTest(), but it allows for streaming input via multiple slots as
     * well as testing against multiple output slots. The caller passes in an integer indicating the
     * number of input slots, an input array, an array containing the expected output, and a lambda
     * for constructing the PlanStage to be tested. The `makeStage` lambda is passed the input stage
     * and input slots, and is expected to return a PlanStage and its output slots. `input` should
     * be an array of subarrays with each subarray having N elements, where N is the number of input
     * slots. `output` should be an array of subarrays with each subarray having M elements, where M
     * is the number of output slots.
     */
    void runTestMulti(int32_t numInputSlots,
                      value::TypeTags inputTag,
                      value::Value inputVal,
                      value::TypeTags expectedTag,
                      value::Value expectedVal,
                      const MakeStageFn<value::SlotVector>& makeStageMulti,
                      bool forceSpill = false,
                      const AssertStageStatsFn& assertStageStats = AssertStageStatsFn{});

    // Similar to above method but returns the result instead of comparing to an expected.
    std::pair<value::TypeTags, value::Value> runTestMulti(
        size_t numInputSlots,
        value::TypeTags inputTag,
        value::Value inputVal,
        const MakeStageFn<value::SlotVector>& makeStageMulti,
        bool forceSpill = false,
        const AssertStageStatsFn& assertStageStats = AssertStageStatsFn{});

    value::SlotIdGenerator* getSlotIdGenerator() {
        return _slotIdGenerator.get();
    }

private:
    std::unique_ptr<PlanYieldPolicySBE> _yieldPolicy;
    std::unique_ptr<value::SlotIdGenerator> _slotIdGenerator;
    std::unique_ptr<value::SpoolIdGenerator> _spoolIdGenerator;
    const MultipleCollectionAccessor* _mca = nullptr;
};

}  // namespace mongo::sbe
