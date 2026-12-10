// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/exec/sbe/expressions/sbe_fn_names.h"
#include "mongo/db/exec/sbe/stages/extract_field_paths.h"
#include "mongo/db/exec/sbe/stages/fetch.h"
#include "mongo/db/exec/sbe/stages/loop_join.h"
#include "mongo/db/exec/sbe/stages/scan.h"
#include "mongo/db/exec/sbe/values/path_request.h"
#include "mongo/db/query/stage_builder/sbe/builder_state.h"
#include "mongo/db/query/stage_builder/sbe/gen_abt_helpers.h"
#include "mongo/db/query/stage_builder/sbe/sbexpr.h"
#include "mongo/util/modules.h"

#include <string_view>

namespace mongo::stage_builder {
inline void makeSbExprOptSbSlotVecHelper(SbExprOptSlotVector& result) {}

template <typename... Ts>
inline void makeSbExprOptSbSlotVecHelper(SbExprOptSlotVector& result, SbExpr expr, Ts&&... rest) {
    result.emplace_back(std::move(expr), boost::none);
    makeSbExprOptSbSlotVecHelper(result, std::forward<Ts>(rest)...);
}

template <typename... Ts>
inline void makeSbExprOptSbSlotVecHelper(SbExprOptSlotVector& result,
                                         std::pair<SbExpr, sbe::value::SlotId> p,
                                         Ts&&... rest) {
    result.emplace_back(std::move(p.first), boost::make_optional(SbSlot{p.second}));
    makeSbExprOptSbSlotVecHelper(result, std::forward<Ts>(rest)...);
}

template <typename... Ts>
inline void makeSbExprOptSbSlotVecHelper(SbExprOptSlotVector& result,
                                         std::pair<SbExpr, SbSlot> p,
                                         Ts&&... rest) {
    result.emplace_back(std::move(p.first), boost::make_optional(p.second));
    makeSbExprOptSbSlotVecHelper(result, std::forward<Ts>(rest)...);
}

template <typename... Ts>
inline void makeSbExprOptSbSlotVecHelper(SbExprOptSlotVector& result,
                                         std::pair<SbExpr, boost::optional<sbe::value::SlotId>> p,
                                         Ts&&... rest) {
    result.emplace_back(std::move(p.first),
                        p.second ? boost::make_optional(SbSlot{*p.second}) : boost::none);
    makeSbExprOptSbSlotVecHelper(result, std::forward<Ts>(rest)...);
}

template <typename... Ts>
inline void makeSbExprOptSbSlotVecHelper(SbExprOptSlotVector& result,
                                         std::pair<SbExpr, boost::optional<SbSlot>> p,
                                         Ts&&... rest) {
    result.emplace_back(std::move(p.first), p.second);
    makeSbExprOptSbSlotVecHelper(result, std::forward<Ts>(rest)...);
}

template <typename... Ts>
auto makeSbExprOptSbSlotVec(Ts&&... pack) {
    SbExprOptSlotVector v;
    if constexpr (sizeof...(pack) > 0) {
        v.reserve(sizeof...(Ts));
        makeSbExprOptSbSlotVecHelper(v, std::forward<Ts>(pack)...);
    }
    return v;
}

struct SbIndexInfoSlots {
    boost::optional<SbSlot> indexIdentSlot;
    boost::optional<SbSlot> indexKeySlot;
    boost::optional<SbSlot> indexKeyPatternSlot;
    boost::optional<SbSlot> snapshotIdSlot;
};

enum class SbIndexInfoType : uint32_t {
    kNoInfo = 0u,
    kIndexIdent = 1u << 0u,
    kIndexKey = 1u << 1u,
    kIndexKeyPattern = 1u << 2u,
    kSnapshotId = 1u << 3u,
};

inline SbIndexInfoType operator&(SbIndexInfoType t1, SbIndexInfoType t2) {
    return static_cast<SbIndexInfoType>(static_cast<uint32_t>(t1) & static_cast<uint32_t>(t2));
}
inline SbIndexInfoType operator|(SbIndexInfoType t1, SbIndexInfoType t2) {
    return static_cast<SbIndexInfoType>(static_cast<uint32_t>(t1) | static_cast<uint32_t>(t2));
}
inline SbIndexInfoType operator^(SbIndexInfoType t1, SbIndexInfoType t2) {
    return static_cast<SbIndexInfoType>(static_cast<uint32_t>(t1) ^ static_cast<uint32_t>(t2));
}
inline SbIndexInfoType operator~(SbIndexInfoType t) {
    return static_cast<SbIndexInfoType>(~static_cast<uint32_t>(t));
}

/**
 * Bounds for a single-range or unbounded scan that the stage builder turns into a ScanStage (or
 * a GenericScanStage when both slots are absent). For non-contiguous multi-range scans, pass in
 * the RecordIdRangeList object directly instead.
 */
struct SbScanBounds {
    boost::optional<SbSlot> minRecordIdSlot;
    boost::optional<SbSlot> maxRecordIdSlot;
    bool includeScanStartRecordId = true;
    bool includeScanEndRecordId = true;
};

/**
 * SbExprBuilder is a helper class that offers numerous methods for building expressions. These
 * methods take all take their input expressions in the form of SbExprs and return their result
 * in the form of an SbExpr.
 */
class SbExprBuilder {
public:
    using CaseValuePair = SbExprPair;

    SbExprBuilder(StageBuilderState& state) : _state(state) {}

    SbExpr cloneExpr(const SbExpr& expr) {
        return expr.clone();
    }

    SbExpr makeVariable(sbe::value::SlotId slotId) {
        return SbVar{slotId};
    }

    SbExpr makeVariable(SbVar var) {
        return var;
    }

    SbExpr makeVariable(sbe::FrameId frameId, sbe::value::SlotId slotId) {
        return SbVar(frameId, slotId);
    }

    SbExpr makeNot(SbExpr e);

    SbExpr makeUnaryOp(abt::Operations unaryOp, SbExpr e);
    SbExpr makeBinaryOp(abt::Operations binaryOp, SbExpr lhs, SbExpr rhs);
    SbExpr makeNaryOp(abt::Operations naryOp, SbExpr::Vector args);

    SbExpr makeConstant(sbe::value::TagValueOwned val);
    SbExpr makeNothingConstant();
    SbExpr makeNullConstant();
    SbExpr makeBoolConstant(bool boolVal);
    SbExpr makeInt32Constant(int32_t num);
    SbExpr makeInt64Constant(int64_t num);
    SbExpr makeDoubleConstant(double num);
    SbExpr makeDecimalConstant(const Decimal128& num);
    SbExpr makeStrConstant(std::string_view str);
    SbExpr makeUndefinedConstant();

    SbExpr makeFunction(sbe::EFn fn, SbExpr::Vector args);

    template <typename... Args>
    inline SbExpr makeFunction(sbe::EFn fn, Args&&... args) {
        return makeFunction(fn, SbExpr::makeSeq(std::forward<Args>(args)...));
    }

    SbExpr makeIf(SbExpr condExpr, SbExpr thenExpr, SbExpr elseExpr);

    SbExpr makeLet(sbe::FrameId frameId, SbExpr::Vector binds, SbExpr expr);

    SbExpr makeLocalLambda(sbe::FrameId frameId, SbExpr expr);
    SbExpr makeLocalLambda2(sbe::FrameId frameId, SbExpr expr);

    SbExpr makeNumericConvert(SbExpr expr, sbe::value::TypeTags tag);

    SbExpr makeFail(ErrorCodes::Error error, std::string_view errorMessage);

    /**
     * Check if expression returns Nothing and return 'altExpr' if so. Otherwise, return the
     * expression.
     */
    SbExpr makeFillEmpty(SbExpr expr, SbExpr altExpr);

    /**
     * Check if expression returns Nothing and return boolean false if so. Otherwise, return the
     * expression.
     */
    SbExpr makeFillEmptyFalse(SbExpr expr);

    /**
     * Check if expression returns Nothing and return boolean true if so. Otherwise, return the
     * expression.
     */
    SbExpr makeFillEmptyTrue(SbExpr expr);

    /**
     * Check if expression returns Nothing and return null if so. Otherwise, return the expression.
     */
    SbExpr makeFillEmptyNull(SbExpr expr);

    /**
     * Check if expression returns Nothing and return undefined if so. Otherwise, return the
     * expression.
     */
    SbExpr makeFillEmptyUndefined(SbExpr expr);

    SbExpr makeIfNullExpr(SbExpr::Vector values);

    SbExpr generateNullOrMissing(SbExpr expr);
    SbExpr generatePositiveCheck(SbExpr expr);
    SbExpr generateNullMissingOrUndefined(SbExpr expr);

    SbExpr generateNullOrMissing(SbVar var);
    SbExpr generateNullMissingOrUndefined(SbVar var);
    SbExpr generateNonStringCheck(SbVar var);
    SbExpr generateNonTimestampCheck(SbVar var);

    /**
     * Generates an expression that checks if the input expression is negative assuming that it has
     * already been verified to have numeric type and to not be NaN.
     */
    SbExpr generateNegativeCheck(SbVar var);

    SbExpr generateNonPositiveCheck(SbVar var);
    SbExpr generateNonNumericCheck(SbVar var);
    SbExpr generateLongLongMinCheck(SbVar var);
    SbExpr generateNonArrayCheck(SbVar var);
    SbExpr generateNonObjectCheck(SbVar var);
    SbExpr generateNullishOrNotRepresentableInt32Check(SbVar var);

    /**
     * Generates an expression that checks if the input expression is NaN _assuming that_ it has
     * already been verified to be numeric.
     */
    SbExpr generateNaNCheck(SbVar var);

    SbExpr generateInfinityCheck(SbVar var);

    /**
     * Generates an expression to check the given variable is a number between -20 and 100
     * inclusive, and is a whole number.
     */
    SbExpr generateInvalidRoundPlaceArgCheck(SbVar var);

    /**
     * Convert a list of case/value pairs into a chain of "If" expressions, with the final else
     * case evaluating to the 'defaultCase' expression.
     */
    SbExpr buildMultiBranchConditional(SbExpr defaultCase) {
        return defaultCase;
    }

    template <typename... Ts>
    SbExpr buildMultiBranchConditional(SbExprPair headCase, Ts... rest) {
        return makeIf(std::move(headCase.first),
                      std::move(headCase.second),
                      buildMultiBranchConditional(std::forward<Ts>(rest)...));
    }

    /**
     * Converts a std::vector of case/value pairs into a chain of "If" expressions in the
     * same manner as the buildMultiBranchConditional() method.
     */
    SbExpr buildMultiBranchConditionalFromCaseValuePairs(std::vector<SbExprPair> caseValPairs,
                                                         SbExpr defaultVal);

    /**
     * Creates a boolean expression tree from given collection of leaf expressions.
     */
    SbExpr makeBooleanOpTree(abt::Operations logicOp, SbExpr::Vector leaves);

    SbExpr makeBooleanOpTree(abt::Operations logicOp, SbExpr lhs, SbExpr rhs);

    std::unique_ptr<sbe::EExpression> lower(SbExpr& e, const VariableTypes* varTypes = nullptr) {
        return e.lower(_state, varTypes);
    }

    sbe::EExpression::Vector lower(SbExpr::Vector& sbExprs,
                                   const VariableTypes* varTypes = nullptr);

    sbe::value::SlotId lower(SbSlot s, const VariableTypes* = nullptr) {
        return s.getId();
    }

    boost::optional<sbe::value::SlotId> lower(boost::optional<SbSlot> s,
                                              const VariableTypes* = nullptr) {
        return s ? boost::make_optional(s->getId()) : boost::none;
    }

    sbe::value::SlotVector lower(const SbSlotVector& sbSlots, const VariableTypes* = nullptr);

    std::vector<sbe::value::SlotVector> lower(const std::vector<SbSlotVector>& sbSlotVectors,
                                              const VariableTypes* varTypes = nullptr);

    sbe::SlotExprPairVector lower(SbExprSlotVector& sbSlotSbExprVec,
                                  const VariableTypes* varTypes = nullptr);

protected:
    StageBuilderState& _state;
};

/**
 * Whether the reads of a loop join's inner side count toward the trial run of its outer side.
 */
enum class InnerTrialRunTracking { kTrack, kExclude };

/**
 * The SbBuilder class extends SbExprBuilder with additional methods for creating SbStages.
 */
class SbBuilder : public SbExprBuilder {
public:
    using SbExprBuilder::lower;

    SbBuilder(StageBuilderState& state, PlanNodeId nodeId)
        : SbExprBuilder(state), _nodeId(nodeId) {}

    inline PlanNodeId getNodeId() const {
        return _nodeId;
    }
    inline void setNodeId(PlanNodeId nodeId) {
        _nodeId = nodeId;
    }

    using MakeScanResult = std::tuple<SbStage, SbSlot, SbSlot, SbSlotVector>;

    MakeScanResult makeScan(UUID collectionUuid,
                            DatabaseName dbName,
                            bool forward = true,
                            std::vector<std::string> scanFieldNames = {},
                            const SbScanBounds& scanBounds = {},
                            const SbIndexInfoSlots& indexInfoSlots = {},
                            sbe::ScanOpenCallback scanOpenCallback = {},
                            boost::optional<SbSlot> oplogTsSlot = boost::none,
                            boost::optional<size_t> maxBatchSize = boost::none);

    // Multi-range overload: produces a MultiRangeClusteredScanStage.
    MakeScanResult makeScan(UUID collectionUuid,
                            DatabaseName dbName,
                            bool forward,
                            std::vector<std::string> scanFieldNames,
                            RecordIdRangeList scanBounds,
                            const SbIndexInfoSlots& indexInfoSlots = {},
                            sbe::ScanOpenCallback scanOpenCallback = {});

    std::tuple<SbStage, SbSlot, SbSlotVector, SbIndexInfoSlots> makeSimpleIndexScan(
        UUID collectionUuid,
        DatabaseName dbName,
        std::string_view indexName,
        const BSONObj& keyPattern,
        bool forward = true,
        SbExpr lowKeyExpr = SbExpr{},
        SbExpr highKeyExpr = SbExpr{},
        sbe::IndexKeysInclusionSet indexKeysToInclude = sbe::IndexKeysInclusionSet{},
        SbIndexInfoType indexInfoTypeMask = SbIndexInfoType::kNoInfo) {
        return makeSimpleIndexScan(VariableTypes{},
                                   std::move(collectionUuid),
                                   std::move(dbName),
                                   indexName,
                                   keyPattern,
                                   forward,
                                   std::move(lowKeyExpr),
                                   std::move(highKeyExpr),
                                   std::move(indexKeysToInclude),
                                   indexInfoTypeMask);
    }

    std::tuple<SbStage, SbSlot, SbSlotVector, SbIndexInfoSlots> makeSimpleIndexScan(
        const VariableTypes& varTypes,
        UUID collectionUuid,
        DatabaseName dbName,
        std::string_view indexName,
        const BSONObj& keyPattern,
        bool forward = true,
        SbExpr lowKeyExpr = SbExpr{},
        SbExpr highKeyExpr = SbExpr{},
        sbe::IndexKeysInclusionSet indexKeysToInclude = sbe::IndexKeysInclusionSet{},
        SbIndexInfoType indexInfoTypeMask = SbIndexInfoType::kNoInfo);

    std::tuple<SbStage, SbSlot, SbSlotVector, SbIndexInfoSlots> makeGenericIndexScan(
        UUID collectionUuid,
        DatabaseName dbName,
        std::string_view indexName,
        const BSONObj& keyPattern,
        bool forward,
        SbExpr boundsExpr,
        key_string::Version version,
        Ordering ordering,
        sbe::IndexKeysInclusionSet indexKeysToInclude,
        SbIndexInfoType indexInfoTypeMask) {
        return makeGenericIndexScan(VariableTypes{},
                                    std::move(collectionUuid),
                                    std::move(dbName),
                                    indexName,
                                    keyPattern,
                                    forward,
                                    std::move(boundsExpr),
                                    version,
                                    ordering,
                                    std::move(indexKeysToInclude),
                                    indexInfoTypeMask);
    }

    std::tuple<SbStage, SbSlot, SbSlotVector, SbIndexInfoSlots> makeGenericIndexScan(
        const VariableTypes& varTypes,
        UUID collectionUuid,
        DatabaseName dbName,
        std::string_view indexName,
        const BSONObj& keyPattern,
        bool forward,
        SbExpr boundsExpr,
        key_string::Version version,
        Ordering ordering,
        sbe::IndexKeysInclusionSet indexKeysToInclude = sbe::IndexKeysInclusionSet{},
        SbIndexInfoType indexInfoTypeMask = SbIndexInfoType::kNoInfo);

    // Returns the forward-only stage and its RecordId output slot: a scalar RecordId when
    // maxIndexKeyBatchCount == 1, or an Int64RecordIdBlock otherwise. No index keys or bitmap are
    // produced.
    std::pair<SbStage, SbSlot> makeBatchedIndexScan(UUID collectionUuid,
                                                    DatabaseName dbName,
                                                    std::string_view indexName,
                                                    SbExpr lowKeyExpr,
                                                    SbExpr highKeyExpr,
                                                    size_t maxIndexKeyBatchCount);

    std::pair<SbStage, SbSlot> makeVirtualScan(sbe::value::TagValueOwned input);

    SbStage makeCoScan(boost::optional<int64_t> numRows = boost::none);

    SbStage makeLimit(SbStage stage, SbExpr limit) {
        return makeLimit(VariableTypes{}, std::move(stage), std::move(limit));
    }

    SbStage makeLimit(const VariableTypes& varTypes, SbStage stage, SbExpr limit);

    SbStage makeLimitSkip(SbStage stage, SbExpr limit, SbExpr skip) {
        return makeLimitSkip(VariableTypes{}, std::move(stage), std::move(limit), std::move(skip));
    }

    SbStage makeLimitSkip(const VariableTypes& varTypes, SbStage stage, SbExpr limit, SbExpr skip);

    inline SbStage makeFilter(SbStage stage, SbExpr condition) {
        return makeFilter(VariableTypes{}, std::move(stage), std::move(condition));
    }

    SbStage makeFilter(const VariableTypes& varTypes, SbStage stage, SbExpr condition);

    inline SbStage makeConstFilter(SbStage stage, SbExpr condition) {
        return makeConstFilter(VariableTypes{}, std::move(stage), std::move(condition));
    }

    SbStage makeConstFilter(const VariableTypes& varTypes, SbStage, SbExpr condition);

    template <typename... Args>
    inline std::pair<SbStage, SbSlotVector> makeProject(SbStage stage, SbExpr arg, Args&&... args) {
        return makeProject(VariableTypes{},
                           std::move(stage),
                           makeSbExprOptSbSlotVec(std::move(arg), std::forward<Args>(args)...));
    }

    template <typename T, typename... Args>
    inline std::pair<SbStage, SbSlotVector> makeProject(SbStage stage,
                                                        std::pair<SbExpr, T> arg,
                                                        Args&&... args) {
        return makeProject(VariableTypes{},
                           std::move(stage),
                           makeSbExprOptSbSlotVec(std::move(arg), std::forward<Args>(args)...));
    }

    inline std::pair<SbStage, SbSlotVector> makeProject(SbStage stage,
                                                        SbExprOptSlotVector projects) {
        return makeProject(VariableTypes{}, std::move(stage), std::move(projects));
    }

    template <typename... Args>
    inline std::pair<SbStage, SbSlotVector> makeProject(const VariableTypes& varTypes,
                                                        SbStage stage,
                                                        SbExpr arg,
                                                        Args&&... args) {
        return makeProject(varTypes,
                           std::move(stage),
                           makeSbExprOptSbSlotVec(std::move(arg), std::forward<Args>(args)...));
    }

    template <typename T, typename... Args>
    inline std::pair<SbStage, SbSlotVector> makeProject(const VariableTypes& varTypes,
                                                        SbStage stage,
                                                        std::pair<SbExpr, T> arg,
                                                        Args&&... args) {
        return makeProject(varTypes,
                           std::move(stage),
                           makeSbExprOptSbSlotVec(std::move(arg), std::forward<Args>(args)...));
    }

    std::pair<SbStage, SbSlotVector> makeProject(const VariableTypes& varTypes,
                                                 SbStage stage,
                                                 SbExprOptSlotVector projects);

    SbStage makeUnique(SbStage stage, SbSlot key);

    SbStage makeUnique(SbStage stage, const SbSlotVector& keys);

    SbStage makeUniqueRoaring(SbStage stage, SbSlot key);

    SbStage makeSort(SbStage stage,
                     const SbSlotVector& orderBy,
                     std::vector<sbe::value::SortDirection> dirs,
                     const SbSlotVector& forwardedSlots,
                     SbExpr limitExpr,
                     size_t memoryLimit) {
        return makeSort(VariableTypes{},
                        std::move(stage),
                        orderBy,
                        std::move(dirs),
                        forwardedSlots,
                        std::move(limitExpr),
                        memoryLimit);
    }

    SbStage makeSort(const VariableTypes& varTypes,
                     SbStage stage,
                     const SbSlotVector& orderBy,
                     std::vector<sbe::value::SortDirection> dirs,
                     const SbSlotVector& forwardedSlots,
                     SbExpr limitExpr,
                     size_t memoryLimit);

    std::tuple<SbStage, SbSlotVector, SbSlotVector> makeHashAgg(
        const VariableTypes& varTypes,
        SbStage stage,
        const SbSlotVector& gbs,
        const SbHashAggAccumulatorVector& accumulatorList,
        boost::optional<sbe::value::SlotId> collatorSlot,
        bool compact);

    std::tuple<SbStage, SbSlotVector, SbSlotVector> makeStreamingAgg(
        const VariableTypes& varTypes,
        SbStage stage,
        const SbSlotVector& gbs,
        const SbSlotVector& cks,
        const SbHashAggAccumulatorVector& accumulatorList,
        boost::optional<sbe::value::SlotId> collatorSlot);

    // Returns the stage, the group-by output slots (parallel to 'groupBySlots'), the accumulator
    // output slots and the output selectivity bitmap slot.
    std::tuple<SbStage, SbSlotVector, SbSlotVector, SbSlot> makeBlockHashAgg(
        const VariableTypes& varTypes,
        SbStage stage,
        const SbSlotVector& groupBySlots,
        SbBlockAggExprVector sbBlockAggExprs,
        SbSlot selectivityBitmapSlot,
        const SbSlotVector& blockAccArgSbSlots,
        SbSlot bitmapInternalSlot,
        const SbSlotVector& accumulatorDataSbSlots,
        SbExprSlotVector mergingExprs);

    std::tuple<SbStage, SbSlotVector> makeAggProject(SbStage stage,
                                                     SbBlockAggExprVector sbBlockAggExprs) {
        return makeAggProject(VariableTypes{}, std::move(stage), std::move(sbBlockAggExprs));
    }

    std::tuple<SbStage, SbSlotVector> makeAggProject(const VariableTypes& varTypes,
                                                     SbStage stage,
                                                     SbBlockAggExprVector sbBlockAggExprs);

    std::tuple<SbStage, SbSlot, SbSlot> makeUnwind(SbStage stage,
                                                   SbSlot inputSlot,
                                                   bool preserveNullAndEmptyArrays);

    std::tuple<SbStage, SbSlot, SbSlotVector, SbSlotVector> makeTsBucketToCellBlock(
        SbStage stage,
        SbSlot bucketSlot,
        const std::vector<sbe::value::PathRequest>& topLevelReqs,
        const std::vector<sbe::value::PathRequest>& traverseReqs,
        const std::string& timeField);

    std::pair<SbStage, SbSlotVector> makeBlockToRow(SbStage stage,
                                                    const SbSlotVector& blockSlots,
                                                    SbSlot bitmapSlot);

    SbStage makeExchangeGather(SbStage stage, const SbSlotVector& inputVals, size_t dop);

    std::pair<SbStage, SbSlotVector> makeUnion(SbStage::Vector stages,
                                               const std::vector<SbSlotVector>& slots);

    std::pair<SbStage, SbSlotVector> makeSortedMerge(SbStage::Vector stages,
                                                     const std::vector<SbSlotVector>& slots,
                                                     const std::vector<SbSlotVector>& keys,
                                                     std::vector<sbe::value::SortDirection> dirs);

    SbStage makeAndHash(SbStage outerStage,
                        SbStage innerStage,
                        const SbSlotVector& outerCondSlots,
                        const SbSlotVector& outerProjectSlots,
                        const SbSlotVector& innerCondSlots,
                        const SbSlotVector& innerProjectSlots,
                        boost::optional<sbe::value::SlotId> collatorSlot);

    std::pair<SbStage, SbSlotVector> makeBranch(SbStage thenStage,
                                                SbStage elseStage,
                                                SbExpr conditionExpr,
                                                const SbSlotVector& thenSlots,
                                                const SbSlotVector& elseSlots) {
        return makeBranch(VariableTypes{},
                          std::move(thenStage),
                          std::move(elseStage),
                          std::move(conditionExpr),
                          thenSlots,
                          elseSlots);
    }

    std::pair<SbStage, SbSlotVector> makeBranch(const VariableTypes& varTypes,
                                                SbStage thenStage,
                                                SbStage elseStage,
                                                SbExpr conditionExpr,
                                                const SbSlotVector& thenSlots,
                                                const SbSlotVector& elseSlots);

    inline SbStage makeLoopJoin(
        SbStage outer,
        SbStage inner,
        const SbSlotVector& outerProjects,
        const SbSlotVector& outerCorrelated,
        const SbSlotVector& innerProjects = SbSlotVector{},
        const SbSlotVector& innerProjectOutputs = SbSlotVector{},
        SbExpr predicate = SbExpr{},
        sbe::JoinType joinType = sbe::JoinType::Inner,
        sbe::IntermediateTrackingBehavior intermediateTracking =
            sbe::IntermediateTrackingBehavior::kNone,
        InnerTrialRunTracking innerTrialRunTracking = InnerTrialRunTracking::kTrack) {
        return makeLoopJoin(VariableTypes{},
                            std::move(outer),
                            std::move(inner),
                            outerProjects,
                            outerCorrelated,
                            innerProjects,
                            innerProjectOutputs,
                            std::move(predicate),
                            joinType,
                            intermediateTracking,
                            innerTrialRunTracking);
    }

    SbStage makeLoopJoin(
        const VariableTypes& varTypes,
        SbStage outer,
        SbStage inner,
        const SbSlotVector& outerProjects,
        const SbSlotVector& outerCorrelated,
        const SbSlotVector& innerProjects = SbSlotVector{},
        const SbSlotVector& innerProjectOutputs = SbSlotVector{},
        SbExpr predicate = SbExpr{},
        sbe::JoinType joinType = sbe::JoinType::Inner,
        sbe::IntermediateTrackingBehavior intermediateTracking =
            sbe::IntermediateTrackingBehavior::kNone,
        InnerTrialRunTracking innerTrialRunTracking = InnerTrialRunTracking::kTrack);

    std::pair<SbStage, SbSlot> makeHashLookup(SbStage localStage,
                                              SbStage foreignStage,
                                              SbSlot localKeySlot,
                                              SbSlot foreignKeySlot,
                                              SbSlot foreignRecordSlot,
                                              SbBlockAggExpr sbBlockAggExpr,
                                              boost::optional<SbSlot> optOutputSlot,
                                              boost::optional<sbe::value::SlotId> collatorSlot) {
        return makeHashLookup(VariableTypes{},
                              std::move(localStage),
                              std::move(foreignStage),
                              localKeySlot,
                              foreignKeySlot,
                              foreignRecordSlot,
                              std::move(sbBlockAggExpr),
                              optOutputSlot,
                              collatorSlot);
    }

    std::pair<SbStage, SbSlot> makeHashLookup(const VariableTypes& varTypes,
                                              SbStage localStage,
                                              SbStage foreignStage,
                                              SbSlot localKeySlot,
                                              SbSlot foreignKeySlot,
                                              SbSlot foreignRecordSlot,
                                              SbBlockAggExpr sbBlockAggExpr,
                                              boost::optional<SbSlot> optOutputSlot,
                                              boost::optional<sbe::value::SlotId> collatorSlot);

    std::pair<SbStage, SbSlot> makeHashLookupUnwind(
        SbStage localStage,
        SbStage foreignStage,
        SbSlot localKeySlot,
        SbSlot foreignKeySlot,
        SbSlot foreignRecordSlot,
        boost::optional<sbe::value::SlotId> collatorSlot,
        sbe::JoinType joinType = sbe::JoinType::Inner,
        boost::optional<sbe::value::SlotId> indexSlot = boost::none) {
        return makeHashLookupUnwind(VariableTypes{},
                                    std::move(localStage),
                                    std::move(foreignStage),
                                    localKeySlot,
                                    foreignKeySlot,
                                    foreignRecordSlot,
                                    collatorSlot,
                                    joinType,
                                    indexSlot);
    }

    std::pair<SbStage, SbSlot> makeHashLookupUnwind(
        const VariableTypes& varTypes,
        SbStage localStage,
        SbStage foreignStage,
        SbSlot localKeySlot,
        SbSlot foreignKeySlot,
        SbSlot foreignRecordSlot,
        boost::optional<sbe::value::SlotId> collatorSlot,
        sbe::JoinType joinType = sbe::JoinType::Inner,
        boost::optional<sbe::value::SlotId> indexSlot = boost::none);

    SbStage makeHashJoin(SbStage outerStage,
                         SbStage innerStage,
                         const SbSlotVector& outerCondSlots,
                         const SbSlotVector& outerProjectSlots,
                         const SbSlotVector& innerCondSlots,
                         const SbSlotVector& innerProjectSlots,
                         boost::optional<sbe::value::SlotId> collatorSlot,
                         boost::optional<size_t> estimatedBuildCardinality,
                         sbe::IntermediateTrackingBehavior intermediateTracking =
                             sbe::IntermediateTrackingBehavior::kNone);

    std::tuple<SbStage, SbSlotVector, SbSlotVector, SbSlotVector> makeMergeJoin(
        SbStage outerStage,
        SbStage innerStage,
        const SbSlotVector& outerKeySlots,
        const SbSlotVector& outerProjectSlots,
        const SbSlotVector& innerKeySlots,
        const SbSlotVector& innerProjectSlots,
        std::vector<sbe::value::SortDirection> dirs);


    struct FetchBuildResult {
        SbStage stage;
        SbSlot recordSlot;
        SbSlot recordIdSlot;
        SbSlotVector scanFieldSlots;
    };
    FetchBuildResult makeFetch(SbStage child,
                               UUID collectionUuid,
                               DatabaseName dbName,
                               SbSlot seekSlot,
                               std::vector<std::string> scanFieldNames,
                               const SbIndexInfoSlots& indexInfoSlots);

    FetchBuildResult makeBatchedFetch(SbStage child,
                                      UUID collectionUuid,
                                      DatabaseName dbName,
                                      SbSlot seekSlot,
                                      std::vector<std::string> scanFieldNames,
                                      size_t maxRecordIdBatchCount);

    SbStage makeExtractFieldPaths(SbStage child,
                                  std::vector<sbe::PathSlot> inputs,
                                  std::vector<sbe::PathSlot> outputs,
                                  PlanNodeId nodeId);

protected:
    SbIndexInfoSlots allocateIndexInfoSlots(SbIndexInfoType indexInfoTypeMask,
                                            const BSONObj& keyPattern);

    SbSlotVector allocateOutSlotsForMergeStage(const std::vector<SbSlotVector>& slots);

    PlanNodeId _nodeId;

private:
    bool useIncreasedSpilling(bool allowDiskUse,
                              SbeHashAggIncreasedSpillingModeEnum forceIncreasedSpillingMode) {
        switch (forceIncreasedSpillingMode) {
            case SbeHashAggIncreasedSpillingModeEnum::kAlways:
                return allowDiskUse;
            case SbeHashAggIncreasedSpillingModeEnum::kNever:
                return false;
            case SbeHashAggIncreasedSpillingModeEnum::kInDebug:
                return kDebugBuild && allowDiskUse;
        }

        tasserted(9915702, "Unknown forceIncreasedSpillingMode");
    }
};
}  // namespace mongo::stage_builder
