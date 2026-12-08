// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/ordering.h"
#include "mongo/db/exec/sbe/match_path.h"
#include "mongo/db/exec/sbe/values/slot.h"
#include "mongo/db/exec/sbe/values/value.h"
#include "mongo/db/pipeline/expression.h"
#include "mongo/db/pipeline/variables.h"
#include "mongo/db/query/compiler/logical_model/projection/projection_ast.h"
#include "mongo/db/query/compiler/logical_model/sort_pattern/sort_pattern.h"
#include "mongo/db/query/compiler/physical_model/query_solution/stage_types.h"
#include "mongo/db/query/stage_builder/sbe/builder_state.h"
#include "mongo/db/query/stage_builder/sbe/sbexpr.h"
#include "mongo/db/query/util/path_tree.h"
#include "mongo/db/repl/oplog.h"
#include "mongo/db/storage/index_entry_comparison.h"
#include "mongo/db/storage/key_string/key_string.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/modules.h"
#include "mongo/util/string_map.h"

#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <boost/none.hpp>
#include <boost/optional/optional.hpp>
// IWYU pragma: no_include "boost/container/detail/std_fwd.hpp"

namespace mongo::projection_ast {
class Projection;
}

namespace mongo {
class AccumulationStatement;
}  // namespace mongo

namespace mongo::stage_builder {

class PlanStageSlots;
struct Environment;
struct PlanStageStaticData;

/**
 * Generates an expression that returns shard key that behaves similarly to
 * ShardKeyPattern::extractShardKeyFromDoc. However, it will not check for arrays in shard key, as
 * it is used only for documents that are already persisted in a sharded collection
 */
SbExpr makeShardKeyForPersistedDocuments(StageBuilderState& state,
                                         const std::vector<sbe::MatchPath>& shardKeyPaths,
                                         const std::vector<bool>& shardKeyHashed,
                                         const PlanStageSlots& slots);

/**
 * Helper functions for converting from BSONObj/BSONArray to SBE Object/Array. Caller owns the SBE
 * Object/Array returned. These helper functions do not assume ownership of the BSONObj/BSONArray.
 */
std::pair<sbe::value::TypeTags, sbe::value::Value> makeValue(const BSONObj& bo);
std::pair<sbe::value::TypeTags, sbe::value::Value> makeValue(const BSONArray& ba);

/**
 * Returns a BSON type mask of all data types coercible to date.
 */
uint32_t dateTypeMask();

struct BuildSortKeysPlan {
    enum Type {
        kTraverseFields,
        kCallGenSortKey,
        kCallGenCheapSortKey,
    };

    Type type = kCallGenSortKey;
    bool needsResultObj = true;
    std::vector<std::string> fieldsForSortKeys;
};

struct SortKeysExprs {
    SbExpr::Vector keyExprs;
    SbExpr parallelArraysCheckExpr;
    SbExpr fullKeyExpr;
};

BuildSortKeysPlan makeSortKeysPlan(const SortPattern& sortPattern,
                                   bool allowCallGenCheapSortKey = false);

SortKeysExprs buildSortKeys(StageBuilderState& state,
                            const BuildSortKeysPlan& plan,
                            const SortPattern& sortPattern,
                            const PlanStageSlots& outputs,
                            SbExpr sortSpecExpr = {});

struct UnfetchedIxscans {
    std::vector<const QuerySolutionNode*> ixscans;
    bool hasFetchesOrCollScans;
};

boost::optional<UnfetchedIxscans> getUnfetchedIxscans(const QuerySolutionNode* root);

/**
 * Retrieves the accumulation op name from 'accStmt' and returns it.
 */
std::string_view getAccumulationOpName(const AccumulationStatement& accStmt);

/**
 * Return true iff 'name' or 'accStmt' is one of $topN, $bottomN, $minN, $maxN, $firstN, or $lastN.
 */
bool isAccumulatorN(std::string_view name);
bool isAccumulatorN(const AccumulationStatement& accStmt);

/**
 * Return true iff 'name' or 'accStmt' is $topN or $bottomN.
 */
bool isTopBottomN(std::string_view name);
bool isTopBottomN(const AccumulationStatement& accStmt);

/**
 * Gets the internal pointer to the SortPattern (if there is one) inside 'accStmt'.
 */
boost::optional<SortPattern> getSortPattern(const AccumulationStatement& accStmt);

/**
 * Creates a SortSpec object from a SortPattern.
 */
std::unique_ptr<sbe::SortSpec> makeSortSpecFromSortPattern(const SortPattern& sortPattern);
std::unique_ptr<sbe::SortSpec> makeSortSpecFromSortPattern(
    const boost::optional<SortPattern>& sortPattern);

std::tuple<SbStage, SbSlot, SbSlot, SbSlotVector> makeLoopJoinForFetch(
    SbStage inputStage,
    std::vector<std::string> fields,
    SbSlot seekRecordIdSlot,
    SbSlot snapshotIdSlot,
    SbSlot indexIdentSlot,
    SbSlot indexKeySlot,
    SbSlot indexKeyPatternSlot,
    boost::optional<SbSlot> prefetchedResultSlot,
    const CollectionPtr& collToFetch,
    StageBuilderState& state,
    PlanNodeId planNodeId,
    SbSlotVector slotsToForward);

/**
 * Given an index key pattern, and a subset of the fields of the index key pattern that are depended
 * on to compute the query, returns the corresponding 'IndexKeysInclusionSet' bit vector and field
 * name vector.
 *
 * For example, suppose that we have an index key pattern {d: 1, c: 1, b: 1, a: 1}, and the caller
 * depends on the set of 'requiredFields' {"b", "d"}. In this case, the pair of return values would
 * be:
 *  - 'IndexKeysInclusionSet' bit vector of 1010
 *  - Field name vector of <"d", "b">
 */
template <typename T>
std::pair<sbe::IndexKeysInclusionSet, std::vector<std::string>> makeIndexKeyInclusionSet(
    const BSONObj& indexKeyPattern, const T& requiredFields) {
    sbe::IndexKeysInclusionSet indexKeyBitset;
    std::vector<std::string> keyFieldNames;
    size_t i = 0;
    for (auto&& elt : indexKeyPattern) {
        if (requiredFields.count(elt.fieldName())) {
            indexKeyBitset.set(i);
            keyFieldNames.push_back(elt.fieldName());
        }

        ++i;
    }

    return {std::move(indexKeyBitset), std::move(keyFieldNames)};
}

inline bool pathIsPrefixOf(std::string_view lhs, std::string_view rhs) {
    return lhs.size() < rhs.size() ? rhs.starts_with(lhs) && rhs[lhs.size()] == '.' : lhs == rhs;
}

inline bool pathsAreConflicting(std::string_view lhs, std::string_view rhs) {
    return lhs.size() < rhs.size() ? pathIsPrefixOf(lhs, rhs) : pathIsPrefixOf(rhs, lhs);
}

using SlotTreeNode = PathTreeNode<boost::optional<SbSlot>>;

std::unique_ptr<SlotTreeNode> buildKeyPatternTree(const BSONObj& keyPattern,
                                                  const SbSlotVector& slots);

SbExpr buildNewObjExpr(StageBuilderState& state, const SlotTreeNode* slotTree);

SbExpr rehydrateIndexKey(StageBuilderState& state,
                         const BSONObj& indexKeyPattern,
                         const SbSlotVector& indexKeySlots);

template <typename T>
inline const char* getRawStringData(const T& str) {
    if constexpr (std::is_same_v<T, std::string_view>) {
        return str.data();
    } else {
        return str.data();
    }
}

enum class BuildPathTreeMode {
    AllowConflictingPaths,
    RemoveConflictingPaths,
    AssertNoConflictingPaths,
};

template <typename T, typename IterT, typename StringT>
inline std::unique_ptr<PathTreeNode<T>> buildPathTreeImpl(const std::vector<StringT>& paths,
                                                          boost::optional<IterT> valsBegin,
                                                          boost::optional<IterT> valsEnd,
                                                          BuildPathTreeMode mode) {
    auto tree = std::make_unique<PathTreeNode<T>>();
    auto valsIt = std::move(valsBegin);

    for (auto&& pathStr : paths) {
        auto path = sbe::MatchPath{pathStr};

        size_t numParts = path.numParts();
        size_t i = 0;

        auto* node = tree.get();
        std::string_view part;
        for (; i < numParts; ++i) {
            part = path.getPart(i);
            auto child = node->findChild(part);
            if (!child) {
                break;
            }
            node = child;
        }

        if (mode == BuildPathTreeMode::AssertNoConflictingPaths) {
            // If mode == AssertNoConflictingPaths, assert that no conflicting paths exist as
            // we build the path tree.
            tassert(7580701,
                    "Expected 'paths' to not contain any conflicting paths",
                    (node->isLeaf() && i == 0) || (!node->isLeaf() && i < numParts));
        } else if (mode == BuildPathTreeMode::RemoveConflictingPaths) {
            if (node->isLeaf() && i != 0) {
                // If 'mode == RemoveConflictingPaths' and we're about to process a path P and we've
                // already processed some other path that is a prefix of P, then ignore P.
                if (valsIt) {
                    ++(*valsIt);
                }

                continue;
            } else if (!node->isLeaf() && i == numParts) {
                // If 'mode == RemoveConflictingPaths' and we're about to process a path P that is a
                // prefix of another path that's already been processed, then delete the children of
                // 'node' to remove the longer conflicting path(s).
                node->clearChildren();
            }
        }

        if (i < numParts) {
            node = node->emplace_back(std::string(part));
            for (++i; i < numParts; ++i) {
                node = node->emplace_back(std::string(path.getPart(i)));
            }
        }

        if (valsIt) {
            tassert(7182003,
                    "Did not expect iterator 'valsIt' to reach the end yet",
                    !valsEnd || *valsIt != *valsEnd);

            node->value = **valsIt;

            ++(*valsIt);
        }
    }

    return tree;
}

/**
 * Builds a path tree from a set of paths and returns the root node of the tree.
 *
 * If 'mode == AllowConflictingPaths', this function will build a tree that contains all paths
 * specified in 'paths' (regardless of whether there are any paths that conflict).
 *
 * If 'mode == RemoveConflictingPaths', when there are two conflicting paths (ex. "a" and "a.b")
 * the conflict is resolved by removing the longer path ("a.b") and keeping the shorter path ("a").
 *
 * If 'mode == AssertNoConflictingPaths', this function will tassert() if it encounters any
 * conflicting paths.
 */
template <typename T, typename StringT>
std::unique_ptr<PathTreeNode<T>> buildPathTree(const std::vector<StringT>& paths,
                                               BuildPathTreeMode mode) {
    return buildPathTreeImpl<T, std::move_iterator<typename std::vector<T>::iterator>, StringT>(
        paths, boost::none, boost::none, mode);
}

/**
 * Builds a path tree from a set of paths, assigns a sequence of values to the sequence of nodes
 * corresponding to each path, and returns the root node of the tree.
 *
 * The 'values' sequence and the 'paths' vector are expected to have the same number of elements.
 * The kth value in the 'values' sequence will be assigned to the node corresponding to the kth path
 * in 'paths'.
 *
 * If 'mode == AllowConflictingPaths', this function will build a tree that contains all paths
 * specified in 'paths' (regardless of whether there are any paths that conflict).
 *
 * If 'mode == RemoveConflictingPaths', when there are two conflicting paths (ex. "a" and "a.b")
 * the conflict is resolved by removing the longer path ("a.b") and keeping the shorter path ("a").
 *
 * If 'mode == AssertNoConflictingPaths', this function will tassert() if it encounters any
 * conflicting paths.
 */
template <typename T, typename IterT, typename StringT>
std::unique_ptr<PathTreeNode<T>> buildPathTree(const std::vector<StringT>& paths,
                                               IterT valuesBegin,
                                               IterT valuesEnd,
                                               BuildPathTreeMode mode) {
    return buildPathTreeImpl<T, IterT, StringT>(
        paths, std::move(valuesBegin), std::move(valuesEnd), mode);
}

template <typename T, typename U>
std::unique_ptr<PathTreeNode<T>> buildPathTree(const std::vector<std::string>& paths,
                                               const std::vector<U>& values,
                                               BuildPathTreeMode mode) {
    tassert(7182004,
            "buildPathTree() expects 'paths' and 'values' to be the same size",
            paths.size() == values.size());

    return buildPathTree<T>(paths, values.begin(), values.end(), mode);
}

template <typename T, typename U>
std::unique_ptr<PathTreeNode<T>> buildPathTree(const std::vector<std::string>& paths,
                                               std::vector<U>&& values,
                                               BuildPathTreeMode mode) {
    tassert(7182005,
            "buildPathTree() expects 'paths' and 'values' to be the same size",
            paths.size() == values.size());

    return buildPathTree<T>(paths,
                            std::make_move_iterator(values.begin()),
                            std::make_move_iterator(values.end()),
                            mode);
}

/**
 * Simple tagged pointer to a projection AST node. This class provides some useful methods for
 * extracting information from the AST node.
 */
class ProjectNode {
public:
    using ASTNode = projection_ast::ASTNode;
    using BooleanConstantASTNode = projection_ast::BooleanConstantASTNode;
    using ExpressionASTNode = projection_ast::ExpressionASTNode;
    using ProjectionSliceASTNode = projection_ast::ProjectionSliceASTNode;

    enum class Type { kBool, kExpr, kSbExpr, kSlice };

    struct Bool {
        bool value;
    };
    struct Expr {
        Expression* expr;
    };
    using Slice = std::pair<int32_t, boost::optional<int32_t>>;

    using VariantType = std::variant<Bool, Expr, SbExpr, Slice>;

    struct Keep {};
    struct Drop {};

    static std::vector<Type> getNodeTypes(const std::vector<ProjectNode>& nodes) {
        std::vector<Type> nodeTypes;
        nodeTypes.reserve(nodes.size());
        for (const auto& node : nodes) {
            nodeTypes.emplace_back(node.type());
        }
        return nodeTypes;
    }

    ProjectNode() = default;

    ProjectNode(Keep) : _data(Bool{true}) {}
    ProjectNode(Drop) : _data(Bool{false}) {}
    ProjectNode(Expression* expr) : _data(Expr{expr}) {}
    ProjectNode(SbExpr sbExpr) : _data(std::move(sbExpr)) {}
    ProjectNode(Slice slice) : _data(slice) {}

    ProjectNode(const BooleanConstantASTNode* n) : _data(Bool{n->value()}) {}
    ProjectNode(const ExpressionASTNode* n) : _data(Expr{n->expressionRaw()}) {}
    ProjectNode(const ProjectionSliceASTNode* n) : _data(Slice{n->limit(), n->skip()}) {}

    ProjectNode clone() const {
        return visit(OverloadedVisitor{[](const Bool& b) {
                                           return b.value ? ProjectNode(Keep{})
                                                          : ProjectNode(Drop{});
                                       },
                                       [](const Expr& e) { return ProjectNode(e.expr); },
                                       [](const SbExpr& e) { return ProjectNode(e.clone()); },
                                       [](const Slice& s) {
                                           return ProjectNode(s);
                                       }},
                     _data);
    }

    Type type() const {
        return visit(OverloadedVisitor{[](const Bool&) { return Type::kBool; },
                                       [](const Expr&) { return Type::kExpr; },
                                       [](const SbExpr&) { return Type::kSbExpr; },
                                       [](const Slice&) {
                                           return Type::kSlice;
                                       }},
                     _data);
    }

    bool isBool() const {
        return type() == Type::kBool;
    }
    bool isExpr() const {
        return type() == Type::kExpr;
    }
    bool isSbExpr() const {
        return type() == Type::kSbExpr;
    }
    bool isSlice() const {
        return type() == Type::kSlice;
    }

    bool getBool() const {
        tassert(7580702, "getBool() expected type() to be kBool", isBool());
        return get<Bool>(_data).value;
    }
    Expression* getExpr() const {
        tassert(7580703, "getExpr() expected type() to be kExpr", isExpr());
        return get<Expr>(_data).expr;
    }
    SbExpr getSbExpr() const {
        tassert(7580715, "getSbExpr() expected type() to be kSbExpr", isSbExpr());
        return get<SbExpr>(_data).clone();
    }
    SbExpr extractSbExpr() {
        tassert(7580716, "getSbExpr() expected type() to be kSbExpr", isSbExpr());
        return std::move(get<SbExpr>(_data));
    }
    Slice getSlice() const {
        tassert(7580704, "getSlice() expected type() to be kSlice", isSlice());
        return get<Slice>(_data);
    }

    bool isKeep() const {
        return type() == Type::kBool && get<Bool>(_data).value == true;
    }
    bool isDrop() const {
        return type() == Type::kBool && get<Bool>(_data).value == false;
    }

private:
    VariantType _data{};
};

/**
 * This function converts from projection AST to a pair of vectors: a vector of field paths and a
 * vector of ProjectNodes.
 */
std::pair<std::vector<std::string>, std::vector<ProjectNode>> getProjectNodes(
    const projection_ast::Projection& projection);

std::vector<ProjectNode> cloneProjectNodes(const std::vector<ProjectNode>& nodes);

/**
 * This method retrieves the values of the specified field paths ('fields') from 'resultSlot'
 * and stores the values into slots.
 *
 * This method returns a pair containing: (1) the updated SBE plan stage tree and; (2) a vector of
 * the slots ('outSlots') containing the field path values.
 *
 * The order of slots in 'outSlots' will match the order of field paths in 'fields'.
 */
std::pair<SbStage, SbSlotVector> projectFieldsToSlots(SbStage stage,
                                                      const std::vector<std::string>& fields,
                                                      boost::optional<SbSlot> resultSlot,
                                                      PlanNodeId nodeId,
                                                      sbe::value::SlotIdGenerator* slotIdGenerator,
                                                      StageBuilderState& state,
                                                      const PlanStageSlots* slots = nullptr);

template <typename T>
inline std::string_view getTopLevelField(const T& path) {
    auto idx = path.find('.');
    return std::string_view(getRawStringData(path), idx != std::string::npos ? idx : path.size());
}

inline std::vector<std::string> getTopLevelFields(const std::vector<std::string>& setOfPaths) {
    StringDataSet topLevelFieldsSet;
    std::vector<std::string> topLevelFields;

    for (size_t i = 0; i < setOfPaths.size(); ++i) {
        auto& path = setOfPaths[i];
        auto field = getTopLevelField(path);

        auto [_, inserted] = topLevelFieldsSet.insert(field);
        if (inserted) {
            topLevelFields.emplace_back(std::string{field});
        }
    }

    return topLevelFields;
}

template <typename T>
inline std::vector<std::string> getTopLevelFields(const T& setOfPaths) {
    std::vector<std::string> topLevelFields;
    StringSet topLevelFieldsSet;

    for (const auto& path : setOfPaths) {
        auto field = getTopLevelField(path);
        if (!topLevelFieldsSet.count(field)) {
            topLevelFields.emplace_back(std::string(field));
            topLevelFieldsSet.emplace(std::string(field));
        }
    }

    return topLevelFields;
}

template <typename T, typename FuncT>
inline std::vector<T> filterVector(std::vector<T> vec, FuncT fn) {
    std::vector<T> result;
    std::copy_if(std::make_move_iterator(vec.begin()),
                 std::make_move_iterator(vec.end()),
                 std::back_inserter(result),
                 fn);
    return result;
}

template <typename T, typename FuncT>
inline std::pair<std::vector<T>, std::vector<T>> splitVector(std::vector<T> vec, FuncT fn) {
    std::pair<std::vector<T>, std::vector<T>> result;
    for (size_t i = 0; i < vec.size(); ++i) {
        if (fn(vec[i])) {
            result.first.emplace_back(std::move(vec[i]));
        } else {
            result.second.emplace_back(std::move(vec[i]));
        }
    }
    return result;
}

template <typename T>
inline std::vector<T> appendVectorUnique(std::vector<T> lhs, std::vector<T> rhs) {
    if (!rhs.empty()) {
        auto valueSet = std::set<T>{lhs.begin(), lhs.end()};
        for (size_t i = 0; i < rhs.size(); ++i) {
            if (valueSet.emplace(rhs[i]).second) {
                lhs.emplace_back(std::move(rhs[i]));
            }
        }
    }
    return lhs;
}

inline std::pair<key_string::Value, key_string::Value> makeKeyStringPair(
    const BSONObj& lowKey,
    bool lowKeyInclusive,
    const BSONObj& highKey,
    bool highKeyInclusive,
    key_string::Version version,
    Ordering ordering,
    bool forward) {
    // Note that 'makeKeyFromBSONKeyForSeek()' is intended to compute the "start" key for an
    // index scan. The logic for computing a "discriminator" for an "end" key is reversed, which
    // is why we use 'makeKeyStringFromBSONKey()' to manually specify the discriminator for the
    // end key.
    key_string::Builder lowBuilder(version);
    IndexEntryComparison::makeKeyStringFromBSONKeyForSeek(
        lowKey, ordering, forward, lowKeyInclusive, lowBuilder);
    key_string::Builder highBuilder(version);
    IndexEntryComparison::makeKeyStringFromBSONKey(highKey,
                                                   ordering,
                                                   forward != highKeyInclusive
                                                       ? key_string::Discriminator::kExclusiveBefore
                                                       : key_string::Discriminator::kExclusiveAfter,
                                                   highBuilder);
    return {lowBuilder.getValueCopy(), highBuilder.getValueCopy()};
}

}  // namespace mongo::stage_builder
