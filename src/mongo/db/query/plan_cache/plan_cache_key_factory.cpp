// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/plan_cache/plan_cache_key_factory.h"

#include "mongo/bson/util/builder.h"
#include "mongo/db/query/canonical_query_encoder.h"
#include "mongo/db/query/collection_query_info.h"
#include "mongo/db/query/indexability.h"
#include "mongo/db/query/plan_cache/plan_cache_key_info.h"
#include "mongo/db/query/planner_ixselect.h"
#include "mongo/db/query/query_settings/query_settings_gen.h"

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>

namespace mongo {
namespace plan_cache_detail {

void encodeIndexabilityForDiscriminators(const MatchExpression* tree,
                                         const IndexToDiscriminatorMap& discriminators,
                                         StringBuilder* keyBuilder) {

    for (auto&& indexAndDiscriminatorPair : discriminators) {
        *keyBuilder << indexAndDiscriminatorPair.second.isMatchCompatibleWithIndex(tree);
    }
}

void encodeIndexabilityRecursive(const MatchExpression* tree,
                                 const PlanCacheIndexabilityState& indexabilityState,
                                 StringBuilder* keyBuilder,
                                 std::string_view parentPath = {}) {
    std::string fullPath;
    // Accumulate the path components from any ancestors with partial paths (eg. $elemMatch) through
    // the tree to the leaves. Leaf expressions as children of these partial-path expressions will
    // have an empty path and would otherwise fail to include the discriminators in the key.
    std::string_view path;
    if (!tree->path().empty()) {
        // This expression has a path component. Either use it, or append it to the parent path.
        if (parentPath.empty()) {
            path = tree->path();
        } else {
            fullPath = std::string{parentPath} + "." + std::string{tree->path()};
            path = fullPath;
        }
    } else {
        path = parentPath;
    }

    // Check for $not first. We don't need to look at 'path' here; if it is non-empty, then
    // we would have checked the relevant path discriminators while vising an ancestor node.
    if (tree->matchType() == MatchExpression::MatchType::NOT) {
        // If the node is not compatible with any type of index, add a single '0' discriminator
        // here. Otherwise add a '1'.
        *keyBuilder << kEncodeDiscriminatorsBegin;
        *keyBuilder << QueryPlannerIXSelect::logicalNodeMayBeSupportedByAnIndex(tree);
        *keyBuilder << kEncodeDiscriminatorsEnd;
    } else if (!path.empty() && tree->getCategory() != MatchExpression::MatchCategory::kLogical) {
        // Skip checking the discriminators for logical nodes like $and/$or. These are not leaf
        // nodes and don't have paths, so they would never affect the indexability.
        const IndexToDiscriminatorMap& discriminators =
            indexabilityState.getPathDiscriminators(path);
        IndexToDiscriminatorMap wildcardDiscriminators =
            indexabilityState.buildWildcardDiscriminators(path);
        if (!discriminators.empty() || !wildcardDiscriminators.empty()) {
            *keyBuilder << kEncodeDiscriminatorsBegin;
            // For each discriminator on this path, append the character '0' or '1'.
            encodeIndexabilityForDiscriminators(tree, discriminators, keyBuilder);
            encodeIndexabilityForDiscriminators(tree, wildcardDiscriminators, keyBuilder);

            *keyBuilder << kEncodeDiscriminatorsEnd;
        }
    }

    for (size_t i = 0; i < tree->numChildren(); ++i) {
        encodeIndexabilityRecursive(tree->getChild(i), indexabilityState, keyBuilder, path);
    }
}

void encodePartialIndexDiscriminatorHelper(
    const MatchExpression* tree,
    CompositeIndexabilityDiscriminator partialIndexDiscriminator,
    bool inNegationOrElemMatchObj,
    StringBuilder* keyBuilder) {
    // At this point, we know the subexpression is not a subset of the partial filter. Mark this in
    // discriminator.
    *keyBuilder << false;
    inNegationOrElemMatchObj |= Indexability::nodeIsNegationOrElemMatchObj(tree);
    const bool isOrExpression = tree->matchType() == MatchExpression::OR;
    for (size_t i = 0; i < tree->numChildren(); ++i) {
        const auto curChild = tree->getChild(i);
        // If a subexpression is an $or that is not under $elemMatch, $not, or $nor, then mark it as
        // eligible, just like the planner does.
        if (!inNegationOrElemMatchObj && isOrExpression &&
            partialIndexDiscriminator.isMatchCompatibleWithIndex(curChild)) {
            *keyBuilder << true;
            continue;
        }
        // Recursively encode the query's children. There may be a subexpression deeper in the tree
        // that is eligible for the partial index.
        encodePartialIndexDiscriminatorHelper(
            curChild, partialIndexDiscriminator, inNegationOrElemMatchObj, keyBuilder);
    }
}

// Encode partial index discriminator using the same algorithm that is used in
// 'QueryPlannerIXSelect::stripInvalidAssignmentsToPartialIndexRoot()'. This is to ensure that the
// plan cache key agrees with the decisions that the planner makes around index eligibility.
void encodePartialIndexDiscriminator(const MatchExpression* tree,
                                     CompositeIndexabilityDiscriminator partialIndexDiscriminator,
                                     StringBuilder* keyBuilder) {
    // If the query is a subset of the partial filter, then we are done.
    if (partialIndexDiscriminator.isMatchCompatibleWithIndex(tree)) {
        *keyBuilder << true;
        return;
    }
    // Otherwise, walk the query and check if subexpressions are subsets of the partial filter and
    // encode the subexpressions' eligibility in the discriminator. This matches the planner's
    // ability to use a partial index for a subexpression of a query even when the original query is
    // not a subset of the partial filter expression.
    encodePartialIndexDiscriminatorHelper(tree,
                                          partialIndexDiscriminator,
                                          Indexability::nodeIsNegationOrElemMatchObj(tree),
                                          keyBuilder);
}

void encodeIndexability(const MatchExpression* tree,
                        const PlanCacheIndexabilityState& indexabilityState,
                        StringBuilder* keyBuilder) {
    // Before encoding the indexability of the leaf MatchExpressions, apply the global
    // discriminators to the expression as a whole. This is for cases such as partial indexes which
    // must discriminate based on the entire query.
    const auto& globalDiscriminators = indexabilityState.getGlobalDiscriminators();
    if (!globalDiscriminators.empty()) {
        *keyBuilder << kEncodeGlobalDiscriminatorsBegin;
        for (auto&& indexAndDiscriminatorPair : globalDiscriminators) {
            encodePartialIndexDiscriminator(tree, indexAndDiscriminatorPair.second, keyBuilder);
        }
        *keyBuilder << kEncodeGlobalDiscriminatorsEnd;
    }

    encodeIndexabilityRecursive(tree, indexabilityState, keyBuilder);
}

PlanCacheKeyInfo makePlanCacheKeyInfo(CanonicalQuery::QueryShapeString&& shapeString,
                                      const MatchExpression* root,
                                      const CollectionPtr& collection,
                                      const query_settings::QuerySettings& querySettings) {

    StringBuilder indexabilityKeyBuilder;
    plan_cache_detail::encodeIndexability(
        root,
        CollectionQueryInfo::get(collection).getPlanCacheIndexabilityState(),
        &indexabilityKeyBuilder);

    return PlanCacheKeyInfo(std::move(shapeString), indexabilityKeyBuilder.str(), querySettings);
}

PlanCacheKey make(const CanonicalQuery& query,
                  const CollectionAcquisition& collection,
                  PlanCacheKeyTag<PlanCacheKey> tag) {
    auto shapeString = canonical_query_encoder::encodeClassic(query);
    return {
        plan_cache_detail::makePlanCacheKeyInfo(std::move(shapeString),
                                                query.getPrimaryMatchExpression(),
                                                collection.getCollectionPtr(),
                                                query.getExpCtx()->getQuerySettings()),
    };
}
}  // namespace plan_cache_detail

}  // namespace mongo
