// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/base/checked_cast.h"
#include "mongo/base/status.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/json.h"
#include "mongo/db/exec/index_path_projection.h"
#include "mongo/db/exec/timeseries/bucket_unpacker.h"
#include "mongo/db/field_ref.h"
#include "mongo/db/index/wildcard_key_generator.h"
#include "mongo/db/index_names.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/pipeline/document_source_group.h"
#include "mongo/db/pipeline/document_source_internal_projection.h"
#include "mongo/db/pipeline/document_source_internal_unpack_bucket.h"
#include "mongo/db/pipeline/expression_context.h"
#include "mongo/db/pipeline/expression_context_builder.h"
#include "mongo/db/pipeline/optimization/optimize.h"
#include "mongo/db/pipeline/pipeline.h"
#include "mongo/db/pipeline/pipeline_d.h"
#include "mongo/db/pipeline/pipeline_factory.h"
#include "mongo/db/pipeline/sbe_pushdown.h"
#include "mongo/db/query/canonical_query.h"
#include "mongo/db/query/collation/collator_interface_mock.h"
#include "mongo/db/query/compiler/metadata/path_arrayness.h"
#include "mongo/db/query/compiler/physical_model/query_solution/query_solution.h"
#include "mongo/db/query/engine_selection.h"
#include "mongo/db/query/multiple_collection_accessor.h"
#include "mongo/db/query/planner_analysis.h"
#include "mongo/db/query/query_knobs/query_knob_configuration_test_util.h"
#include "mongo/db/query/query_planner.h"
#include "mongo/db/query/query_planner_params.h"
#include "mongo/db/query/query_planner_test_fixture.h"
#include "mongo/db/query/query_planner_test_lib.h"
#include "mongo/db/shard_role/shard_catalog/index_catalog_entry_mock.h"
#include "mongo/db/shard_role/shard_catalog/index_descriptor.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"

#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <boost/optional/optional.hpp>
#include <boost/smart_ptr/intrusive_ptr.hpp>

namespace {
using namespace mongo;

/**
 * Make a minimal IndexEntry from just a key pattern. A dummy name will be added.
 */
IndexEntry buildSimpleIndexEntry(const BSONObj& kp, WildcardProjection* wcProjection = nullptr) {
    return {kp,
            IndexNames::nameToType(IndexNames::findPluginName(kp)),
            IndexConfig::kLatestIndexVersion,
            false,
            {},
            {},
            false,
            false,
            CoreIndexInfo::Identifier("test_foo"),
            {},
            wcProjection};
}

class QueryPlannerPipelinePushdownTest : public QueryPlannerTest {
protected:
    QueryPlannerPipelinePushdownTest() : QueryPlannerTest() {
        secondaryCollMap.emplace(kSecondaryNamespace, CollectionInfo());
    }

    static std::shared_ptr<const PathArrayness> makePathArrayness(
        const BSONObj& keyPattern, const MultikeyPaths& multikeyPaths) {
        auto pathArrayness = std::make_shared<PathArrayness>();
        pathArrayness->addPathsFromIndexKeyPattern(keyPattern, multikeyPaths, true);
        return pathArrayness;
    }

    // Presents the planner with a $** index over 'keyPattern', with multikey paths recorded in
    // 'multikeyPathSet' as $** indexes do, in the keys themselves. Modeled on
    // QueryPlannerWildcardTest::addWildcardIndex.
    void addWildcardIndex(const BSONObj& keyPattern,
                          const std::set<FieldRef>& multikeyPathSet = {}) {
        wildcardProjection = WildcardKeyGenerator::createProjectionExecutor(keyPattern, BSONObj());

        IndexSpec spec;
        spec.version(1).name(kWildcardIndexName).addKeys(keyPattern);
        auto descriptor = IndexDescriptor(IndexNames::WILDCARD, spec.toBSON());

        params.mainCollectionInfo.indexes.push_back(
            {keyPattern,
             IndexType::INDEX_WILDCARD,
             IndexConfig::kLatestIndexVersion,
             !multikeyPathSet.empty(),
             {},  // multikeyPaths
             multikeyPathSet,
             false,  // sparse
             false,  // unique
             IndexEntry::Identifier{kWildcardIndexName},
             BSON("wildcardProjection" << BSONObj()),
             wildcardProjection.get_ptr(),
             std::make_shared<IndexCatalogEntryMock>(nullptr,
                                                     nullptr,
                                                     "" /* ident */,
                                                     std::move(descriptor),
                                                     false /* isFrozen */,
                                                     nullptr,
                                                     nullptr)});
    }

    void assertGroupRoot(const QuerySolution& solution, bool eligibleForStreamingGroup) {
        auto* root = solution.root();
        ASSERT_EQUALS(root->getType(), StageType::STAGE_GROUP) << root->toString();
        ASSERT_EQUALS(static_cast<const GroupNode*>(root)->eligibleForStreamingGroup,
                      eligibleForStreamingGroup)
            << root->toString();
    }

    std::vector<boost::intrusive_ptr<DocumentSource>> makeInnerPipelineStages(
        const Pipeline& pipeline) {
        std::vector<boost::intrusive_ptr<DocumentSource>> stages;
        for (auto&& source : pipeline.getSources()) {
            stages.emplace_back(source);
        }
        return stages;
    }

    /*
     * Builds a pipeline from raw input.
     */
    std::unique_ptr<Pipeline> buildTestPipeline(const std::vector<BSONObj>& rawPipeline) {
        expCtx->addResolvedNamespaces({kSecondaryNamespace});
        return pipeline_factory::makePipeline(
            rawPipeline, expCtx, pipeline_factory::kOptionsMinimal);
    }

    const NamespaceString kSecondaryNamespace =
        NamespaceString::createNamespaceString_forTest("test.other");
    std::map<NamespaceString, CollectionInfo> secondaryCollMap;
    const std::string kWildcardIndexName = "test_wildcard";
    boost::optional<WildcardProjection> wildcardProjection;
};

TEST_F(QueryPlannerPipelinePushdownTest, PushdownOfASingleGroup) {
    const std::vector<BSONObj> rawPipeline = {
        fromjson("{$group: {_id: '$_id', count: {$sum: '$x'}}}"),
    };
    auto pipeline = buildTestPipeline(rawPipeline);

    runQueryWithPipeline(fromjson("{x: 1}"), makeInnerPipelineStages(*pipeline.get()));

    // 'runQueryWithPipeline()' only does planning of the find subsystem.
    ASSERT_EQUALS(getNumSolutions(), 1U);
    ASSERT(QueryPlannerTestLib::solutionMatches("{cscan: {dir:1, filter: {x:1}}}", solns[0]->root())
               .isOK())
        << solns[0]->root()->toString();

    // Check the plan after lowering $group into the find subsystem.
    ASSERT(!cq->cqPipeline().empty());
    auto solution =
        QueryPlanner::extendWithAggPipeline(*cq, std::move(solns[0]), /*secondaryCollInfos=*/{});
    ASSERT_OK(QueryPlannerTestLib::solutionMatches(
        "{group: {key: {_id: '$_id'}, accs: [{count: {$sum: '$x'}}], node: "
        "{cscan: {dir:1, filter: {x:1}}}"
        "}}",
        solution->root()))
        << solution->root()->toString();
}

TEST_F(QueryPlannerPipelinePushdownTest, PushdownOfGroupCarriesNonArrayIdFields) {
    const std::vector<BSONObj> rawPipeline = {
        fromjson("{$group: {_id: {x: '$a', y: '$b'}, count: {$sum: '$c'}}}"),
    };
    auto pipeline = buildTestPipeline(rawPipeline);
    checked_cast<DocumentSourceGroup&>(*pipeline->getSources().front())
        .setNonArrayIdFields({"_id.x"});

    runQueryWithPipeline(fromjson("{x: 1}"), makeInnerPipelineStages(*pipeline.get()));
    ASSERT_EQUALS(getNumSolutions(), 1U);

    auto solution =
        QueryPlanner::extendWithAggPipeline(*cq, std::move(solns[0]), /*secondaryCollInfos=*/{});
    ASSERT_EQ(checked_cast<const GroupNode&>(*solution->root()).nonArrayIdFields,
              OrderedPathSet({"_id.x"}));
}

TEST_F(QueryPlannerPipelinePushdownTest, PushdownOfTwoGroups) {
    const std::vector<BSONObj> rawPipeline = {
        fromjson("{$group: {_id: '$_id', count: {$sum: '$x'}}}"),
        fromjson("{$group: {_id: '$_id', count: {$min: '$count'}}}"),
    };
    auto pipeline = buildTestPipeline(rawPipeline);

    runQueryWithPipeline(fromjson("{x: 1}"), makeInnerPipelineStages(*pipeline.get()));

    // 'runQueryWithPipeline()' only does planning of the find subsystem.
    ASSERT_EQUALS(getNumSolutions(), 1U);
    ASSERT(QueryPlannerTestLib::solutionMatches("{cscan: {dir:1, filter: {x:1}}}", solns[0]->root())
               .isOK())
        << solns[0]->root()->toString();

    // Check the plan after lowering $group into the find subsystem.
    ASSERT(!cq->cqPipeline().empty());
    auto solution =
        QueryPlanner::extendWithAggPipeline(*cq, std::move(solns[0]), /*secondaryCollInfos=*/{});
    ASSERT_OK(QueryPlannerTestLib::solutionMatches(
        "{group: {key: {_id: '$_id'}, accs: [{count: {$min: '$count'}}], node: "
        "{group: {key: {_id: '$_id'}, accs: [{count: {$sum: '$x'}}], node: "
        "{cscan: {dir:1, filter: {x:1}}}"
        "}}"
        "}}",
        solution->root()))
        << solution->root()->toString();
}

TEST_F(QueryPlannerPipelinePushdownTest, PushdownOfOneGroupWithMultipleAccumulators) {
    const std::vector<BSONObj> rawPipeline = {
        fromjson("{$group: {_id: '$_id', count: {$sum: '$x'}, m: {$min: '$y'}}}"),
    };
    auto pipeline = buildTestPipeline(rawPipeline);

    runQueryWithPipeline(fromjson("{x: 1}"), makeInnerPipelineStages(*pipeline.get()));

    // 'runQueryWithPipeline()' only does planning of the find subsystem.
    ASSERT_EQUALS(getNumSolutions(), 1U);
    ASSERT(QueryPlannerTestLib::solutionMatches("{cscan: {dir:1, filter: {x:1}}}", solns[0]->root())
               .isOK())
        << solns[0]->root()->toString();

    // Check the plan after lowering $group into the find subsystem.
    ASSERT(!cq->cqPipeline().empty());
    auto solution =
        QueryPlanner::extendWithAggPipeline(*cq, std::move(solns[0]), /*secondaryCollInfos=*/{});
    ASSERT_OK(QueryPlannerTestLib::solutionMatches(
        "{group: {key: {_id: '$_id'}, accs: [{count: {$sum: '$x'}}, {m: {$min: '$y'}}], node: "
        "{cscan: {dir:1, filter: {x:1}}}"
        "}}",
        solution->root()))
        << solution->root()->toString();
}

TEST_F(QueryPlannerPipelinePushdownTest, PushdownOfASingleLookup) {
    const std::vector<BSONObj> rawPipeline = {
        fromjson("{$lookup: {from: '" + std::string{kSecondaryNamespace.coll()} +
                 "', localField: 'x', foreignField: 'y', as: 'out'}}"),
    };
    auto pipeline = buildTestPipeline(rawPipeline);

    runQueryWithPipeline(fromjson("{x: 1}"), makeInnerPipelineStages(*pipeline.get()));

    // 'runQueryWithPipeline()' only does planning of the find subsystem.
    ASSERT_EQUALS(getNumSolutions(), 1U);
    ASSERT(QueryPlannerTestLib::solutionMatches("{cscan: {dir:1, filter: {x:1}}}", solns[0]->root())
               .isOK())
        << solns[0]->root()->toString();

    // Check the plan after lowering $lookup into the find subsystem.
    ASSERT(!cq->cqPipeline().empty());
    auto solution = QueryPlanner::extendWithAggPipeline(*cq, std::move(solns[0]), secondaryCollMap);
    ASSERT_OK(QueryPlannerTestLib::solutionMatches(
        "{eq_lookup: {foreignCollection: '" + kSecondaryNamespace.toString_forTest() +
            "', joinFieldLocal: 'x', joinFieldForeign: 'y', joinField: 'out', "
            "strategy: 'NestedLoopJoin', node: "
            "{cscan: {dir:1, filter: {x:1}}}}}",
        solution->root()))
        << solution->root()->toString();
}

TEST_F(QueryPlannerPipelinePushdownTest, PushdownOfTwoLookups) {
    const std::vector<BSONObj> rawPipeline = {
        fromjson("{$lookup: {from: '" + std::string{kSecondaryNamespace.coll()} +
                 "', localField: 'x', foreignField: 'y', as: 'out'}}"),
        fromjson("{$lookup: {from: '" + std::string{kSecondaryNamespace.coll()} +
                 "', localField: 'a', foreignField: 'b', as: 'c'}}"),
    };
    auto pipeline = buildTestPipeline(rawPipeline);

    runQueryWithPipeline(fromjson("{x: 1}"), makeInnerPipelineStages(*pipeline.get()));

    // 'runQueryWithPipeline()' only does planning of the find subsystem.
    ASSERT_EQUALS(getNumSolutions(), 1U);
    ASSERT(QueryPlannerTestLib::solutionMatches("{cscan: {dir:1, filter: {x:1}}}", solns[0]->root())
               .isOK())
        << solns[0]->root()->toString();

    // Check the plan after lowering both $lookups into the find subsystem.
    ASSERT(!cq->cqPipeline().empty());
    auto solution = QueryPlanner::extendWithAggPipeline(*cq, std::move(solns[0]), secondaryCollMap);
    ASSERT_OK(QueryPlannerTestLib::solutionMatches(
        "{eq_lookup: {foreignCollection: '" + kSecondaryNamespace.toString_forTest() +
            "', joinFieldLocal: 'a', joinFieldForeign: 'b', joinField: 'c', "
            "strategy: 'NestedLoopJoin', node: "
            "{eq_lookup: {foreignCollection: '" +
            kSecondaryNamespace.toString_forTest() +
            "', joinFieldLocal: 'x', joinFieldForeign: 'y', joinField: 'out',"
            "strategy: 'NestedLoopJoin', node: {cscan: {dir:1, filter: {x:1}}}}}}}",
        solution->root()))
        << solution->root()->toString();
}

TEST_F(QueryPlannerPipelinePushdownTest, DeferredBatchingOnlyRewritesMainCollectionAccess) {
    unittest::ServerParameterGuard batching{"featureFlagBatchedIndexScanFetch", true};
    params.mainCollectionInfo.options = QueryPlannerParams::CONSUME_ALL_ORDER_INSENSITIVE;
    addIndex(BSON("a" << 1));
    secondaryCollMap[kSecondaryNamespace].indexes.push_back(buildSimpleIndexEntry(BSON("y" << 1)));
    auto pipeline = buildTestPipeline(
        {fromjson("{$lookup: {from: 'other', localField: 'a', foreignField: 'y', as: 'out'}}"),
         fromjson("{$group: {_id: null, total: {$sum: '$c'}}}")});
    runQueryWithPipeline(fromjson("{a: {$gt: 0}}"), makeInnerPipelineStages(*pipeline));
    ASSERT_EQ(solns.size(), 1U);
    auto* trialFetch = solns[0]->root()->getFirstNodeByType(STAGE_FETCH).first;
    ASSERT(trialFetch);
    ASSERT_EQ(checked_cast<const FetchNode*>(trialFetch)->batchingHint,
              FetchNode::BatchingHint::kDisallow);

    auto solution = QueryPlanner::extendWithAggPipeline(
        *cq, std::move(solns[0]), secondaryCollMap, /*skipProjectGroupOptimization=*/true);
    QueryPlannerAnalysis::applyBatchedFetch(*cq, params, *solution);
    auto* lookup = solution->root()->getFirstNodeByType(STAGE_EQ_LOOKUP).first;
    ASSERT(lookup);
    ASSERT_EQ(lookup->children.size(), 2U);
    ASSERT_EQ(lookup->children[0]->getType(), STAGE_FETCH) << solution->toString();
    ASSERT_EQ(checked_cast<const FetchNode*>(lookup->children[0].get())->batchingHint,
              FetchNode::BatchingHint::kAllowBatching);
    ASSERT_EQ(lookup->children[1]->getType(), STAGE_FETCH) << solution->toString();
    ASSERT_EQ(checked_cast<const FetchNode*>(lookup->children[1].get())->batchingHint,
              FetchNode::BatchingHint::kDisallow);
    auto* foreignScan = lookup->children[1]->getFirstNodeByType(STAGE_IXSCAN).first;
    ASSERT(foreignScan);
    ASSERT_FALSE(checked_cast<const IndexScanNode*>(foreignScan)->allowBatching);
    ASSERT_TRUE(solution->eligibleForBatchedIndexScanFetch);
}

TEST_F(QueryPlannerPipelinePushdownTest, DeferredBatchingSkipsCollatedLookupIndex) {
    unittest::ServerParameterGuard batching{"featureFlagBatchedIndexScanFetch", true};
    params.mainCollectionInfo.options = QueryPlannerParams::CONSUME_ALL_ORDER_INSENSITIVE;
    addIndex(BSON("a" << 1));

    CollatorInterfaceMock collator(CollatorInterfaceMock::MockType::kReverseString);
    auto foreignIndex = buildSimpleIndexEntry(BSON("y" << 1));
    foreignIndex.collator = &collator;
    secondaryCollMap[kSecondaryNamespace].indexes.push_back(std::move(foreignIndex));

    auto pipeline = buildTestPipeline(
        {fromjson("{$lookup: {from: 'other', localField: 'a', foreignField: 'y', as: 'out'}}")});
    runQueryWithPipeline(fromjson("{a: {$gt: 0}}"), makeInnerPipelineStages(*pipeline));
    cq->getExpCtx()->setAllowDiskUse(false);
    ASSERT_EQ(solns.size(), 1U);

    auto solution = QueryPlanner::extendWithAggPipeline(
        *cq, std::move(solns[0]), secondaryCollMap, /*skipProjectGroupOptimization=*/true);
    ASSERT_EQ(solution->root()->getType(), STAGE_EQ_LOOKUP);
    const auto& lookup = checked_cast<const EqLookupNode&>(*solution->root());
    ASSERT_EQ(lookup.lookupStrategy, EqLookupNode::LookupStrategy::kDynamicIndexedLoopJoin);
    ASSERT_EQ(lookup.children.size(), 3U);  // Local plan, foreign index plan, and fallback scan.
    ASSERT_EQ(lookup.children[0]->getType(), STAGE_FETCH) << solution->toString();
    ASSERT_EQ(lookup.children[0]->children.size(), 1U);
    ASSERT_EQ(lookup.children[0]->children[0]->getType(), STAGE_IXSCAN) << solution->toString();

    // Recomputing properties after rewriting the local fetch must not visit the collated
    // foreign IXSCAN: its bounds are supplied by the join at runtime.
    QueryPlannerAnalysis::applyBatchedFetch(*cq, params, *solution);
    ASSERT_EQ(lookup.children[0]->getType(), STAGE_FETCH) << solution->toString();
    ASSERT_EQ(checked_cast<const FetchNode*>(lookup.children[0].get())->batchingHint,
              FetchNode::BatchingHint::kAllowBatching);
    ASSERT_TRUE(solution->eligibleForBatchedIndexScanFetch);
    ASSERT_EQ(lookup.children[1]->getType(), STAGE_FETCH) << solution->toString();
    auto* foreignScan = lookup.children[1]->getFirstNodeByType(STAGE_IXSCAN).first;
    ASSERT(foreignScan);
    const auto* foreignIxscan = checked_cast<const IndexScanNode*>(foreignScan);
    ASSERT_EQ(foreignIxscan->index.collator, &collator);
    ASSERT_FALSE(foreignIxscan->allowBatching);
}

TEST_F(QueryPlannerPipelinePushdownTest, PushdownOfASingleLookupUsingWildcardIndex) {
    // A single-path wildcard index covering the foreign field routes $lookup to SBE's dynamic
    // indexed loop join. The resulting index scan's key pattern must have the '$_path' component
    // inserted ahead of the foreign field, since that's the real on-disk key shape of a wildcard
    // index (see extendWithAggPipeline()).
    auto wcProjection = WildcardKeyGenerator::createProjectionExecutor(BSON("$**" << 1), BSONObj());
    secondaryCollMap[kSecondaryNamespace].indexes.push_back(
        buildSimpleIndexEntry(BSON("$**" << 1), &wcProjection));

    const std::vector<BSONObj> rawPipeline = {
        fromjson("{$lookup: {from: '" + std::string{kSecondaryNamespace.coll()} +
                 "', localField: 'x', foreignField: 'y', as: 'out'}}"),
    };
    auto pipeline = buildTestPipeline(rawPipeline);

    runQueryWithPipeline(fromjson("{x: 1}"), makeInnerPipelineStages(*pipeline.get()));

    ASSERT_EQUALS(getNumSolutions(), 1U);
    ASSERT(!cq->cqPipeline().empty());
    auto solution = QueryPlanner::extendWithAggPipeline(*cq, std::move(solns[0]), secondaryCollMap);

    // The eq_lookup matcher's 'node' field only checks the local-side plan (children[0]); it has
    // no support for inspecting the foreign-side index scan, so we check that part directly.
    ASSERT_OK(QueryPlannerTestLib::solutionMatches(
        "{eq_lookup: {foreignCollection: '" + kSecondaryNamespace.toString_forTest() +
            "', joinFieldLocal: 'x', joinFieldForeign: 'y', joinField: 'out', "
            "strategy: 'DynamicIndexedLoopJoin', node: "
            "{cscan: {dir:1, filter: {x:1}}}}}",
        solution->root()))
        << solution->root()->toString();

    auto* eqLookupNode = static_cast<EqLookupNode*>(solution->root());
    ASSERT_EQUALS(eqLookupNode->children[1]->getType(), STAGE_FETCH);
    auto* fetchNode = static_cast<FetchNode*>(eqLookupNode->children[1].get());
    ASSERT_EQUALS(fetchNode->children[0]->getType(), STAGE_IXSCAN);
    auto* ixScanNode = static_cast<IndexScanNode*>(fetchNode->children[0].get());

    // The real on-disk shape of a wildcard index key is {$_path: 1, <field>: 1}, not just
    // {<field>: 1}, so '$_path' must be inserted ahead of the foreign field.
    ASSERT_BSONOBJ_EQ(ixScanNode->index.keyPattern, fromjson("{'$_path': 1, y: 1}"));
    ASSERT_EQUALS(ixScanNode->index.multikeyPaths.size(), 2U);
    ASSERT_TRUE(ixScanNode->index.multikey);
    ASSERT_TRUE(ixScanNode->shouldDedup);
}

TEST_F(QueryPlannerPipelinePushdownTest, PushdownOfTwoLookupsAndTwoGroups) {
    const std::vector<BSONObj> rawPipeline = {
        fromjson("{$lookup: {from: '" + std::string{kSecondaryNamespace.coll()} +
                 "', localField: 'x', foreignField: 'y', as: 'out'}}"),
        fromjson("{$group: {_id: '$out', count: {$sum: '$x'}}}"),
        fromjson("{$lookup: {from: '" + std::string{kSecondaryNamespace.coll()} +
                 "', localField: 'a', foreignField: 'b', as: 'c'}}"),
        fromjson("{$group: {_id: '$c', count: {$min: '$count'}}}"),
    };
    auto pipeline = buildTestPipeline(rawPipeline);

    runQueryWithPipeline(fromjson("{x: 1}"), makeInnerPipelineStages(*pipeline.get()));

    // 'runQueryWithPipeline()' only does planning of the find subsystem.
    ASSERT_EQUALS(getNumSolutions(), 1U);
    ASSERT(QueryPlannerTestLib::solutionMatches("{cscan: {dir:1, filter: {x:1}}}", solns[0]->root())
               .isOK())
        << solns[0]->root()->toString();

    // Check the plan after lowering the $groups and $lookups into the find subsystem.
    ASSERT(!cq->cqPipeline().empty());
    auto solution = QueryPlanner::extendWithAggPipeline(*cq, std::move(solns[0]), secondaryCollMap);
    ASSERT_OK(QueryPlannerTestLib::solutionMatches(
        "{group: {key: {_id: '$c'}, accs: [{count: {$min: '$count'}}], node: "
        "{eq_lookup: {foreignCollection: '" +
            kSecondaryNamespace.toString_forTest() +
            "', joinFieldLocal: 'a', joinFieldForeign: 'b', joinField: 'c', "
            "strategy: 'NestedLoopJoin', node: "
            "{group: {key: {_id: '$out'}, accs: [{count: {$sum: '$x'}}], node: "
            "{eq_lookup: {foreignCollection: '" +
            kSecondaryNamespace.toString_forTest() +
            "', joinFieldLocal: 'x', joinFieldForeign: 'y', joinField: 'out',"
            "strategy: 'NestedLoopJoin', node: "
            "{cscan: {dir:1, filter: {x:1}}}}}}}}}}}",
        solution->root()))
        << solution->root()->toString();
}

// Tests for removeInclusionProjectionBelowGroup: the optimizer eliminates a $project that sits
// directly below a $group when the group doesn't actually read the projected fields.
//
// These tests construct a DocumentSourceInternalProjection directly (the stage type that
// extendWithAggPipeline recognises as a pushdown-able $project) so they can exercise the
// QSN-level optimisation without requiring trySbeEngine to be set.

TEST_F(QueryPlannerPipelinePushdownTest, ComputedProjectionBeforeZeroDependencyGroupIsEliminated) {
    // Pipeline: [$_internalProjection({k0: {$add: ['$a', '$b']}}), $group({_id: null, total: {$sum:
    // 1}})] The $group has no field dependencies (_id is constant null, accumulator is constant 1).
    // Even though the $project computes an expression, its output is entirely unused by the $group,
    // so the optimizer should eliminate the intermediate projection node.
    auto projStage = make_intrusive<DocumentSourceInternalProjection>(
        expCtx, fromjson("{k0: {$add: ['$a', '$b']}}"), InternalProjectionPolicyEnum::kAggregate);

    const std::vector<BSONObj> rawGroupPipeline = {
        fromjson("{$group: {_id: null, total: {$sum: 1}}}"),
    };
    auto groupPipeline = buildTestPipeline(rawGroupPipeline);
    auto stages = makeInnerPipelineStages(*groupPipeline);
    stages.insert(stages.begin(), projStage);

    runQueryWithPipeline(BSONObj(), std::move(stages));
    ASSERT_EQUALS(getNumSolutions(), 1U);

    auto solution =
        QueryPlanner::extendWithAggPipeline(*cq, std::move(solns[0]), /*secondaryCollInfos=*/{});
    ASSERT_OK(QueryPlannerTestLib::solutionMatches(
        "{group: {key: {_id: {$const: null}}, accs: [{total: {$sum: {$const: 1}}}], "
        "node: {cscan: {dir: 1}}}}",
        solution->root()))
        << solution->root()->toString();
}

TEST_F(QueryPlannerPipelinePushdownTest,
       ComputedProjectionBeforeGroupWithFieldDepsIsNotEliminated) {
    // Pipeline: [$_internalProjection({k0: {$add: ['$a', '$b']}}), $group({_id: null, total: {$sum:
    // '$k0'}})] The $group accumulates over field 'k0' (computed by the $project), so
    // requiredFields is non-empty.  The projection must be preserved.
    auto projStage = make_intrusive<DocumentSourceInternalProjection>(
        expCtx, fromjson("{k0: {$add: ['$a', '$b']}}"), InternalProjectionPolicyEnum::kAggregate);

    const std::vector<BSONObj> rawGroupPipeline = {
        fromjson("{$group: {_id: null, total: {$sum: '$k0'}}}"),
    };
    auto groupPipeline = buildTestPipeline(rawGroupPipeline);
    auto stages = makeInnerPipelineStages(*groupPipeline);
    stages.insert(stages.begin(), projStage);

    runQueryWithPipeline(BSONObj(), std::move(stages));
    ASSERT_EQUALS(getNumSolutions(), 1U);

    auto solution =
        QueryPlanner::extendWithAggPipeline(*cq, std::move(solns[0]), /*secondaryCollInfos=*/{});
    // The direct-to-cscan pattern must NOT match — a proj node must still be present between the
    // group and the cscan.
    ASSERT_NOT_OK(QueryPlannerTestLib::solutionMatches(
        "{group: {key: {_id: {$const: null}}, accs: [{total: {$sum: '$k0'}}], "
        "node: {cscan: {dir: 1}}}}",
        solution->root()))
        << solution->root()->toString();
}

TEST_F(QueryPlannerPipelinePushdownTest,
       MixedProjectionBeforeGroupReadingOnlyPassthroughFieldIsEliminated) {
    // Pipeline: [$_internalProjection({k0: {$add: ['$a', '$b']}, b: 1}), $group({_id: '$b',
    // cnt: {$sum: 1}})] The projection is mixed: 'k0' is computed, 'b' is a plain pass-through.
    // The $group only reads 'b', which isFieldRetainedExactly returns true for, so the
    // projection should be eliminated.
    auto projStage = make_intrusive<DocumentSourceInternalProjection>(
        expCtx,
        fromjson("{k0: {$add: ['$a', '$b']}, b: 1}"),
        InternalProjectionPolicyEnum::kAggregate);

    const std::vector<BSONObj> rawGroupPipeline = {
        fromjson("{$group: {_id: '$b', cnt: {$sum: 1}}}"),
    };
    auto groupPipeline = buildTestPipeline(rawGroupPipeline);
    auto stages = makeInnerPipelineStages(*groupPipeline);
    stages.insert(stages.begin(), projStage);

    runQueryWithPipeline(BSONObj(), std::move(stages));
    ASSERT_EQUALS(getNumSolutions(), 1U);

    auto solution =
        QueryPlanner::extendWithAggPipeline(*cq, std::move(solns[0]), /*secondaryCollInfos=*/{});
    ASSERT_OK(QueryPlannerTestLib::solutionMatches(
        "{group: {key: {_id: '$b'}, accs: [{cnt: {$sum: {$const: 1}}}], "
        "node: {cscan: {dir: 1}}}}",
        solution->root()))
        << solution->root()->toString();
}

TEST_F(QueryPlannerPipelinePushdownTest,
       MixedProjectionBeforeGroupReadingComputedFieldIsNotEliminated) {
    // Pipeline: [$_internalProjection({k0: {$add: ['$a', '$b']}, b: 1}), $group({_id: '$k0'})]
    // The $group reads 'k0', which is a computed field in the projection.
    // isFieldRetainedExactly('k0') is false, so the projection must be preserved.
    auto projStage = make_intrusive<DocumentSourceInternalProjection>(
        expCtx,
        fromjson("{k0: {$add: ['$a', '$b']}, b: 1}"),
        InternalProjectionPolicyEnum::kAggregate);

    const std::vector<BSONObj> rawGroupPipeline = {
        fromjson("{$group: {_id: '$k0'}}"),
    };
    auto groupPipeline = buildTestPipeline(rawGroupPipeline);
    auto stages = makeInnerPipelineStages(*groupPipeline);
    stages.insert(stages.begin(), projStage);

    runQueryWithPipeline(BSONObj(), std::move(stages));
    ASSERT_EQUALS(getNumSolutions(), 1U);

    auto solution =
        QueryPlanner::extendWithAggPipeline(*cq, std::move(solns[0]), /*secondaryCollInfos=*/{});
    // The direct-to-cscan pattern must NOT match — a proj node must still be present between the
    // group and the cscan.
    ASSERT_NOT_OK(QueryPlannerTestLib::solutionMatches(
        "{group: {key: {_id: '$k0'}, accs: [], node: {cscan: {dir: 1}}}}", solution->root()))
        << solution->root()->toString();
}

TEST_F(QueryPlannerPipelinePushdownTest,
       ExclusionProjectionNotExcludingRequiredFieldsIsEliminatedBeforeGroup) {
    // Pipeline: [$_internalProjection({c: 0}), $group({_id: '$a', total: {$sum: '$b'}})]
    // {c: 0} retains 'a' and 'b' exactly (isFieldRetainedExactly returns true for fields not
    // mentioned in an exclusion), so the optimizer should eliminate the projection.
    auto projStage = make_intrusive<DocumentSourceInternalProjection>(
        expCtx, fromjson("{c: 0}"), InternalProjectionPolicyEnum::kAggregate);

    const std::vector<BSONObj> rawGroupPipeline = {
        fromjson("{$group: {_id: '$a', total: {$sum: '$b'}}}"),
    };
    auto groupPipeline = buildTestPipeline(rawGroupPipeline);
    auto stages = makeInnerPipelineStages(*groupPipeline);
    stages.insert(stages.begin(), projStage);

    runQueryWithPipeline(BSONObj(), std::move(stages));
    ASSERT_EQUALS(getNumSolutions(), 1U);

    auto solution =
        QueryPlanner::extendWithAggPipeline(*cq, std::move(solns[0]), /*secondaryCollInfos=*/{});
    ASSERT_OK(QueryPlannerTestLib::solutionMatches(
        "{group: {key: {_id: '$a'}, accs: [{total: {$sum: '$b'}}], "
        "node: {cscan: {dir: 1}}}}",
        solution->root()))
        << solution->root()->toString();
}

class StreamingGroupPlanningTest : public QueryPlannerPipelinePushdownTest {
protected:
    void setUp() override {
        QueryPlannerPipelinePushdownTest::setUp();
        params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    }

    std::unique_ptr<QuerySolution> planAggregate(
        const std::vector<BSONObj>& rawPipeline,
        std::shared_ptr<const PathArrayness> pathArrayness,
        std::unique_ptr<CollatorInterface> collator = nullptr) {
        planCandidates(rawPipeline, std::move(pathArrayness), std::move(collator));
        ASSERT_EQUALS(getNumSolutions(), 1U);
        return extendCandidate(std::move(solns[0]));
    }

    std::unique_ptr<QuerySolution> extendCandidate(std::unique_ptr<QuerySolution> candidate) {
        auto solution = QueryPlanner::extendWithAggPipeline(
            *cq, std::move(candidate), {}, /*skipProjectGroupOptimization=*/true);
        QueryPlannerAnalysis::applyBatchedFetch(*cq, params, *solution);
        return QueryPlannerAnalysis::removeInclusionProjectionBelowGroup(std::move(solution));
    }

    void planCandidates(const std::vector<BSONObj>& rawPipeline,
                        std::shared_ptr<const PathArrayness> pathArrayness,
                        std::unique_ptr<CollatorInterface> collator = nullptr,
                        bool deferPipelinePushdown = false) {
        clearState();
        expCtx = ExpressionContextBuilder{}
                     .opCtx(opCtx.get())
                     .ns(nss)
                     .collator(std::move(collator))
                     .build();
        expCtx->setPathArraynessForNss(nss, std::move(pathArrayness));
        auto pipeline =
            pipeline_factory::makePipeline(rawPipeline, expCtx, pipeline_factory::kOptionsMinimal);
        pipeline_optimization::optimizePipeline(*pipeline);

        cq = uassertStatusOK(createCanonicalQuery(expCtx, nss, *pipeline));
        cq->setSbeCompatible(markQueriesSbeCompatible);
        if (deferPipelinePushdown) {
            deferredPipeline = std::move(pipeline);
        } else {
            attachPipelineStages(
                MultipleCollectionAccessor{},
                pipeline.get(),
                /*needsMerge=*/false,
                cq.get(),
                std::make_unique<QueryPlannerParams>(QueryPlannerParams::ArgsForTest{}));
        }

        auto statusWithSolns = QueryPlanner::plan(*cq, params);
        ASSERT_OK(statusWithSolns.getStatus());
        solns = std::move(statusWithSolns.getValue());
    }

    static std::shared_ptr<const PathArrayness> nonArray(const BSONObj& keyPattern) {
        return makePathArrayness(keyPattern, MultikeyPaths(keyPattern.nFields()));
    }

    static const OrderedPathSet& rootNonArrayIdFields(const QuerySolution& solution) {
        return checked_cast<const GroupNode&>(*solution.root()).nonArrayIdFields;
    }

    std::unique_ptr<Pipeline> deferredPipeline;
};

using StreamingGroupEligibilityTest = StreamingGroupPlanningTest;

TEST_F(StreamingGroupEligibilityTest, EligibleForCoveredIndexSort) {
    addIndex(fromjson("{a: 1}"));

    auto solution = planAggregate({fromjson("{$match: {a: {$gt: 0}}}"),
                                   fromjson("{$group: {_id: '$a', total: {$sum: '$a'}}}")},
                                  nonArray(fromjson("{a: 1}")));
    assertGroupRoot(*solution, true);
    ASSERT_EQ(rootNonArrayIdFields(*solution), OrderedPathSet({"_id"}));
}

class StreamingGroupNodeTest : public StreamingGroupPlanningTest {
protected:
    unittest::ServerParameterGuard streamingGroupEnabled{"featureFlagSbeStreamingGroup", true};
};

class StreamingGroupBatchedFetchTest : public StreamingGroupNodeTest {
protected:
    void setUp() override {
        StreamingGroupNodeTest::setUp();
        // Model the hint set by PipelineD::prepareExecutor() for an order-insensitive $group.
        params.mainCollectionInfo.options |= QueryPlannerParams::CONSUME_ALL_ORDER_INSENSITIVE;
    }

    void assertFetchBatching(const QuerySolution& solution, bool batched) {
        assertFetchBatching(solution, batched, batched);
    }

    void assertFetchBatching(const QuerySolution& solution, bool batched, bool eligible) {
        auto* fetch = solution.root()->getFirstNodeByType(STAGE_FETCH).first;
        ASSERT(fetch) << solution.toString();
        ASSERT_EQ(checked_cast<const FetchNode*>(fetch)->batchingHint,
                  batched ? FetchNode::BatchingHint::kAllowBatching
                          : FetchNode::BatchingHint::kDisallow)
            << solution.toString();
        auto* scan = solution.root()->getFirstNodeByType(STAGE_IXSCAN).first;
        ASSERT(scan);
        ASSERT_EQ(checked_cast<const IndexScanNode*>(scan)->allowBatching, batched);
        ASSERT_EQ(solution.eligibleForBatchedIndexScanFetch, eligible);
    }

    unittest::ServerParameterGuard batchedFetchEnabled{"featureFlagBatchedIndexScanFetch", true};
};

TEST_F(StreamingGroupBatchedFetchTest, DeferredPushdownPreservesStreamingGroup) {
    addIndex(fromjson("{a: 1, b: 1}"));
    planCandidates(
        {fromjson("{$match: {a: 5}}"), fromjson("{$group: {_id: '$b', total: {$sum: '$c'}}}")},
        nonArray(fromjson("{a: 1, b: 1}")),
        nullptr,
        /*deferPipelinePushdown=*/true);
    ASSERT_TRUE(cq->cqPipeline().empty());
    ASSERT_TRUE(cq->aggWithNonEmptyPipeline());
    ASSERT_EQ(solns.size(), 1U);
    assertFetchBatching(*solns[0], false);

    auto solution = std::move(solns[0]);
    ASSERT_EQ(extendSolutionAndSelectEngine(solution,
                                            opCtx.get(),
                                            cq.get(),
                                            deferredPipeline.get(),
                                            MultipleCollectionAccessor{},
                                            params),
              EngineChoice::kSbe);
    ASSERT_EQ(solution->root()->getType(), STAGE_STREAMING_GROUP) << solution->toString();
    assertFetchBatching(*solution, false);
}

TEST_F(StreamingGroupBatchedFetchTest, DeferredPushdownBatchesAfterChoosingHashGroup) {
    addIndex(fromjson("{a: 1}"));
    planCandidates({fromjson("{$match: {a: {$gt: 0}, b: 42}}"),
                    fromjson("{$group: {_id: null, docs: {$addToSet: '$$ROOT'}}}")},
                   nonArray(fromjson("{a: 1}")),
                   nullptr,
                   /*deferPipelinePushdown=*/true);
    ASSERT_TRUE(cq->cqPipeline().empty());
    ASSERT_EQ(solns.size(), 1U);
    assertFetchBatching(*solns[0], false);

    auto solution = std::move(solns[0]);
    const auto* trialFetch =
        checked_cast<const FetchNode*>(solution->root()->getFirstNodeByType(STAGE_FETCH).first);
    ASSERT(trialFetch);
    ASSERT(trialFetch->filter);
    const auto* trialFilter = trialFetch->filter.get();
    const auto trialFilterBson = trialFilter->serialize();
    const auto* trialScan = checked_cast<const IndexScanNode*>(trialFetch->children[0].get());
    const auto fetchId = trialFetch->nodeId();
    const auto scanId = trialScan->nodeId();
    ASSERT_EQ(extendSolutionAndSelectEngine(solution,
                                            opCtx.get(),
                                            cq.get(),
                                            deferredPipeline.get(),
                                            MultipleCollectionAccessor{},
                                            params),
              EngineChoice::kSbe);
    assertGroupRoot(*solution, false);
    assertFetchBatching(*solution, true);
    // Explain mappings keep their node identities and classic trial stages keep their filter.
    ASSERT_EQ(solution->root()->getFirstNodeByType(STAGE_FETCH).first, trialFetch);
    ASSERT_EQ(trialFetch->nodeId(), fetchId);
    ASSERT(trialFetch->filter);
    ASSERT_EQ(trialFetch->filter.get(), trialFilter);
    ASSERT(trialFetch->staleKeyFilter);
    ASSERT(trialFetch->staleKeyFilter->equivalent(cq->getPrimaryMatchExpression()));
    ASSERT_BSONOBJ_EQ(trialFilter->serialize(), trialFilterBson);
    ASSERT_EQ(trialFetch->children[0].get(), trialScan);
    ASSERT_EQ(trialScan->nodeId(), scanId);
    ASSERT_TRUE(trialScan->allowBatching);
    const auto boundary = solution->unextendedRootId();
    ASSERT_NE(boundary, kEmptyPlanNodeId);
    ASSERT_EQ(solution->removePathFromExtension(boundary), 1);
    ASSERT_EQ(solution->root()->nodeId(), boundary);
}

TEST_F(StreamingGroupBatchedFetchTest, StreamingGroupTakesPrecedenceOverBatchedFetch) {
    addIndex(fromjson("{a: 1, b: 1}"));

    for (bool enabled : {false, true}) {
        unittest::ServerParameterGuard flag{"featureFlagBatchedIndexScanFetch", enabled};
        auto solution = planAggregate(
            {fromjson("{$match: {a: 5}}"), fromjson("{$group: {_id: '$b', total: {$sum: '$c'}}}")},
            nonArray(fromjson("{a: 1, b: 1}")));
        ASSERT_EQ(solution->root()->getType(), STAGE_STREAMING_GROUP)
            << "featureFlagBatchedIndexScanFetch enabled: " << enabled << '\n'
            << solution->toString();
        assertFetchBatching(*solution, false);
    }
}

TEST_F(StreamingGroupBatchedFetchTest, IneligibleGroupAllowsBatchedFetch) {
    addIndex(fromjson("{a: 1, b: 1}"));

    auto solution = planAggregate({fromjson("{$match: {a: {$gt: 0}}}"),
                                   fromjson("{$group: {_id: '$b', total: {$sum: '$c'}}}")},
                                  nonArray(fromjson("{a: 1, b: 1}")));
    assertGroupRoot(*solution, false);
    assertFetchBatching(*solution, true);
}

TEST_F(StreamingGroupBatchedFetchTest, DisabledStreamingGroupAllowsBatchedFetch) {
    unittest::ServerParameterGuard disabled{"featureFlagSbeStreamingGroup", false};
    addIndex(fromjson("{a: 1, b: 1}"));

    auto solution = planAggregate(
        {fromjson("{$match: {a: 5}}"), fromjson("{$group: {_id: '$b', total: {$sum: '$c'}}}")},
        nonArray(fromjson("{a: 1, b: 1}")));
    // Eligibility was recorded before batching, independently of the streaming-group flag.
    assertGroupRoot(*solution, true);
    assertFetchBatching(*solution, true);
}

// TODO SERVER-140039: Revisit the batching expectation for this pipeline.
TEST_F(StreamingGroupBatchedFetchTest, ClassicKeepsTheRankedSolution) {
    unittest::ServerParameterGuard forceClassic{"internalQueryFrameworkControl",
                                                "forceClassicEngine"};
    addIndex(fromjson("{a: 1}"));
    planCandidates({fromjson("{$match: {a: {$gt: 0}}}"),
                    fromjson("{$group: {_id: '$a', total: {$sum: '$c'}}}")},
                   nonArray(fromjson("{a: 1}")),
                   nullptr,
                   /*deferPipelinePushdown=*/true);
    ASSERT_TRUE(cq->cqPipeline().empty());
    ASSERT_EQ(solns.size(), 1U);
    assertFetchBatching(*solns[0], false);

    auto solution = std::move(solns[0]);
    const auto rankedHash = solution->hash();
    const auto* rankedRoot = solution->root();
    ASSERT_EQ(extendSolutionAndSelectEngine(solution,
                                            opCtx.get(),
                                            cq.get(),
                                            deferredPipeline.get(),
                                            MultipleCollectionAccessor{},
                                            params),
              EngineChoice::kClassic);
    ASSERT_FALSE(solution->hasNode(STAGE_GROUP));
    ASSERT_FALSE(solution->hasNode(STAGE_STREAMING_GROUP));
    assertFetchBatching(*solution, false);
    ASSERT_EQ(solution->root(), rankedRoot);
    ASSERT_EQ(solution->hash(), rankedHash);
}

// TODO SERVER-140039: Revisit the batching expectation for this pipeline.
TEST_F(StreamingGroupBatchedFetchTest, SkipThenSortDoesNotBatchWithSbeRestricted) {
    unittest::ServerParameterGuard restrictedSbe{"internalQueryFrameworkControl",
                                                 "trySbeRestricted"};
    setMarkQueriesSbeCompatible(true);
    // The sort cannot make the cursor order-insensitive: $skip consumes its input first.
    params.mainCollectionInfo.options &= ~QueryPlannerParams::CONSUME_ALL_ORDER_INSENSITIVE;
    addIndex(fromjson("{a: 1}"));
    planCandidates(
        {fromjson("{$match: {a: {$gt: 0}}}"), fromjson("{$skip: 1}"), fromjson("{$sort: {b: 1}}")},
        nonArray(fromjson("{a: 1}")),
        nullptr,
        /*deferPipelinePushdown=*/true);
    // Canonicalization absorbs the skip, but not the sort that follows it.
    ASSERT_TRUE(cq->aggWithNonEmptyPipeline());
    ASSERT_FALSE(cq->getSortPattern());
    ASSERT_EQ(deferredPipeline->size(), 1U);
    ASSERT_EQ(solns.size(), 1U);
    ASSERT_TRUE(solns[0]->hasNode(STAGE_SKIP));
    assertFetchBatching(*solns[0], false);

    auto solution = std::move(solns[0]);
    ASSERT_EQ(extendSolutionAndSelectEngine(solution,
                                            opCtx.get(),
                                            cq.get(),
                                            deferredPipeline.get(),
                                            MultipleCollectionAccessor{},
                                            params),
              EngineChoice::kClassic);
    ASSERT_FALSE(solution->hasExtension());
    assertFetchBatching(*solution, false);
}

TEST_F(StreamingGroupBatchedFetchTest, LateBatchingRemovesImpreciseExpressionFilters) {
    addIndex(fromjson("{a: 1}"));
    auto solution = planAggregate({fromjson("{$match: {a: 1, $expr: {$eq: ['$c', 123]}}}"),
                                   fromjson("{$group: {_id: null, total: {$sum: '$c'}}}")},
                                  nonArray(fromjson("{a: 1}")));
    assertFetchBatching(*solution, true);
    ASSERT_STRING_CONTAINS(cq->getPrimaryMatchExpression()->serialize().toString(),
                           "$_internalExprEq");
    auto* fetch =
        checked_cast<const FetchNode*>(solution->root()->getFirstNodeByType(STAGE_FETCH).first);
    ASSERT(fetch->staleKeyFilter);
    const auto filter = fetch->staleKeyFilter->serialize().toString();
    ASSERT_STRING_CONTAINS(filter, "$expr");
    ASSERT_STRING_OMITS(filter, "$_internalExprEq");
}

TEST_F(StreamingGroupBatchedFetchTest, LaterPipelineSortDoesNotAuthorizeBatching) {
    params.mainCollectionInfo.options &= ~QueryPlannerParams::CONSUME_ALL_ORDER_INSENSITIVE;
    addIndex(fromjson("{a: 1}"));
    // Supply the complete prefix directly to exercise a sort after an order-sensitive group,
    // independently of whether engine selection currently allows pushing down that sort.
    auto pipeline = buildTestPipeline({fromjson("{$group: {_id: '$b', first: {$first: '$c'}}}"),
                                       fromjson("{$sort: {first: 1}}")});
    runQueryWithPipeline(fromjson("{a: {$gt: 0}}"), makeInnerPipelineStages(*pipeline));
    ASSERT_EQ(solns.size(), 1U);
    auto solution = extendCandidate(std::move(solns[0]));
    ASSERT_EQ(solution->root()->getType(), STAGE_SORT_DEFAULT) << solution->toString();
    assertFetchBatching(*solution, false);
}

TEST_F(StreamingGroupBatchedFetchTest, BlockingSortAllowsStreamingGroupAndBatchedFetch) {
    addIndex(fromjson("{a: 1}"));

    auto solution = planAggregate({fromjson("{$match: {a: {$gt: 0}}}"),
                                   fromjson("{$sort: {b: 1}}"),
                                   fromjson("{$group: {_id: '$b', total: {$sum: '$c'}}}")},
                                  nonArray(fromjson("{a: 1, b: 1}")));
    ASSERT_EQ(solution->root()->getType(), STAGE_STREAMING_GROUP) << solution->toString();
    assertFetchBatching(*solution, true);
}

TEST_F(StreamingGroupNodeTest, BuildsStreamingGroupNodeWhenEligible) {
    addIndex(fromjson("{a: 1, b: 1}"));

    auto solution = planAggregate({fromjson("{$match: {a: {$gt: 0}}}"),
                                   fromjson("{$group: {_id: {x: '$a', y: '$b'}, n: {$sum: 1}}}")},
                                  nonArray(fromjson("{a: 1, b: 1}")));
    auto* root = solution->root();
    ASSERT_EQUALS(root->getType(), StageType::STAGE_STREAMING_GROUP) << root->toString();
}

TEST_F(StreamingGroupNodeTest, BuildsStreamingGroupNodeWhenWillBeMerged) {
    addIndex(fromjson("{a: 1}"));

    auto solution =
        planAggregate({fromjson("{$match: {a: {$gt: 0}}}"),
                       fromjson("{$group: {_id: '$a', total: {$sum: '$a'}, $willBeMerged: true}}")},
                      nonArray(fromjson("{a: 1}")));
    ASSERT_EQ(solution->root()->getType(), STAGE_STREAMING_GROUP) << solution->toString();
    ASSERT_TRUE(checked_cast<const StreamingGroupNode&>(*solution->root()).willBeMerged);
}

TEST_F(StreamingGroupNodeTest, BuildsGroupNodeWhenIneligible) {
    addIndex(fromjson("{a: 1, b: 1}"));

    auto solution = planAggregate({fromjson("{$match: {a: {$gt: 0}}}"),
                                   fromjson("{$group: {_id: '$b', total: {$sum: '$b'}}}")},
                                  nonArray(fromjson("{a: 1, b: 1}")));
    assertGroupRoot(*solution, false);
}

TEST_F(StreamingGroupNodeTest, BuildsGroupNodeWhenFlagOff) {
    unittest::ServerParameterGuard disabled{"featureFlagSbeStreamingGroup", false};
    addIndex(fromjson("{a: 1}"));

    auto solution = planAggregate({fromjson("{$match: {a: {$gt: 0}}}"),
                                   fromjson("{$group: {_id: '$a', total: {$sum: '$a'}}}")},
                                  nonArray(fromjson("{a: 1}")));
    assertGroupRoot(*solution, true);
}

TEST_F(StreamingGroupNodeTest, BuildsGroupNodeWhenKnobDisablesStreamingGroup) {
    QueryKnobGuardForTest disabled{opCtx.get(), "internalQuerySbeDisableStreamingGroup", true};
    addIndex(fromjson("{a: 1}"));

    auto solution = planAggregate({fromjson("{$match: {a: {$gt: 0}}}"),
                                   fromjson("{$group: {_id: '$a', total: {$sum: '$a'}}}")},
                                  nonArray(fromjson("{a: 1}")));
    assertGroupRoot(*solution, true);
}

TEST_F(StreamingGroupNodeTest, StreamingGroupNodeKeepsNonArrayIdFields) {
    addIndex(fromjson("{a: 1}"));

    auto solution = planAggregate({fromjson("{$match: {a: {$gt: 0}}}"),
                                   fromjson("{$group: {_id: '$a', total: {$sum: '$a'}}}")},
                                  nonArray(fromjson("{a: 1}")));
    ASSERT_EQUALS(solution->root()->getType(), StageType::STAGE_STREAMING_GROUP);
    ASSERT_EQ(rootNonArrayIdFields(*solution), OrderedPathSet({"_id"}));
}

TEST_F(StreamingGroupNodeTest, BuildsGroupNodeForGroupAfterGroup) {
    auto solution = planAggregate({fromjson("{$match: {_id: {$gt: 0}}}"),
                                   fromjson("{$group: {_id: '$_id', n: {$sum: 1}}}"),
                                   fromjson("{$group: {_id: '$_id', total: {$sum: '$n'}}}")},
                                  nonArray(fromjson("{_id: 1}")));
    assertGroupRoot(*solution, false);
    ASSERT_EQUALS(solution->root()->children[0]->getType(), StageType::STAGE_STREAMING_GROUP)
        << solution->root()->toString();
}

TEST_F(StreamingGroupNodeTest, InclusionProjectionBelowStreamingGroupIsElided) {
    addIndex(fromjson("{a: 1, b: 1}"));

    auto solution = planAggregate(
        {fromjson("{$match: {a: 5}}"), fromjson("{$group: {_id: '$b', total: {$sum: '$c'}}}")},
        nonArray(fromjson("{a: 1, b: 1}")));
    auto* root = solution->root();
    ASSERT_EQUALS(root->getType(), StageType::STAGE_STREAMING_GROUP) << root->toString();
    ASSERT_EQUALS(root->children[0]->getType(), StageType::STAGE_FETCH) << root->toString();
}

TEST_F(StreamingGroupNodeTest, ComputedProjectionBelowStreamingGroupIsElided) {
    addIndex(fromjson("{a: 1}"));

    // The group reads only 'a' and 'c', which the projection retains exactly. The computed field
    // 'k0' is unused, so evaluating it for every document is wasted work.
    auto solution =
        planAggregate({fromjson("{$match: {a: {$gte: 0}}}"),
                       fromjson("{$project: {_id: 0, a: 1, c: 1, k0: {$concat: ['$x', '$y']}}}"),
                       fromjson("{$group: {_id: '$a', total: {$sum: '$c'}}}")},
                      nonArray(fromjson("{a: 1}")));
    auto* root = solution->root();
    ASSERT_EQUALS(root->getType(), StageType::STAGE_STREAMING_GROUP) << root->toString();
    ASSERT_EQUALS(root->children[0]->getType(), StageType::STAGE_FETCH) << root->toString();
}

TEST_F(StreamingGroupNodeTest, ProjectionComputingGroupedFieldIsKeptBelowStreamingGroup) {
    addIndex(fromjson("{a: 1}"));

    // The group reads 'k0', which the projection computes, so the projection must stay. The group
    // key 'a' is still retained exactly, so the group remains a streaming group.
    auto solution = planAggregate({fromjson("{$match: {a: {$gte: 0}}}"),
                                   fromjson("{$project: {_id: 0, a: 1, k0: {$add: ['$c', 1]}}}"),
                                   fromjson("{$group: {_id: '$a', total: {$sum: '$k0'}}}")},
                                  nonArray(fromjson("{a: 1}")));
    auto* root = solution->root();
    ASSERT_EQUALS(root->getType(), StageType::STAGE_STREAMING_GROUP) << root->toString();
    ASSERT_EQUALS(root->children[0]->getType(), StageType::STAGE_PROJECTION_DEFAULT)
        << root->toString();
}

TEST_F(StreamingGroupNodeTest, CoveredProjectionBelowStreamingGroupIsKept) {
    addIndex(fromjson("{a: 1, b: 1}"));

    // The index covers the group, so the projection is a PROJECTION_COVERED over the IXSCAN, which
    // removeInclusionProjectionBelowGroup() leaves in place, as it does for a GROUP.
    auto solution = planAggregate({fromjson("{$match: {a: {$gt: 0}}}"),
                                   fromjson("{$group: {_id: {x: '$a', y: '$b'}, n: {$sum: 1}}}")},
                                  nonArray(fromjson("{a: 1, b: 1}")));
    auto* root = solution->root();
    ASSERT_EQUALS(root->getType(), StageType::STAGE_STREAMING_GROUP) << root->toString();
    ASSERT_EQUALS(root->children[0]->getType(), StageType::STAGE_PROJECTION_COVERED)
        << root->toString();
    ASSERT_EQUALS(root->children[0]->children[0]->getType(), StageType::STAGE_IXSCAN)
        << root->toString();
}

TEST_F(StreamingGroupNodeTest, ComputedProjectionOverIndexScanBelowStreamingGroupIsElided) {
    addIndex(fromjson("{a: 1}"));

    // The index covers the projection, so there is no FETCH below it. The group reads only 'a', so
    // it can consume the index keys directly.
    auto solution = planAggregate({fromjson("{$match: {a: {$gte: 0}}}"),
                                   fromjson("{$project: {_id: 0, a: 1, k0: {$add: ['$a', 1]}}}"),
                                   fromjson("{$group: {_id: '$a', n: {$sum: 1}}}")},
                                  nonArray(fromjson("{a: 1}")));
    auto* root = solution->root();
    ASSERT_EQUALS(root->getType(), StageType::STAGE_STREAMING_GROUP) << root->toString();
    ASSERT_EQUALS(root->children[0]->getType(), StageType::STAGE_IXSCAN) << root->toString();
}

TEST_F(StreamingGroupEligibilityTest, EligibleAfterEqualityPrefix) {
    addIndex(fromjson("{a: 1, b: 1}"));

    auto solution = planAggregate(
        {fromjson("{$match: {a: 5}}"), fromjson("{$group: {_id: '$b', total: {$sum: '$b'}}}")},
        nonArray(fromjson("{a: 1, b: 1}")));
    assertGroupRoot(*solution, true);
}

TEST_F(StreamingGroupEligibilityTest, EligibleForDescendingSort) {
    addIndex(fromjson("{a: -1}"));

    auto solution = planAggregate({fromjson("{$match: {a: {$gt: 0}}}"),
                                   fromjson("{$group: {_id: '$a', total: {$sum: '$a'}}}")},
                                  nonArray(fromjson("{a: -1}")));
    assertGroupRoot(*solution, true);
}

TEST_F(StreamingGroupEligibilityTest, EligibleForLeadingSort) {
    addIndex(fromjson("{a: 1}"));

    auto solution = planAggregate(
        {fromjson("{$sort: {a: 1}}"), fromjson("{$group: {_id: '$a', total: {$sum: '$a'}}}")},
        nonArray(fromjson("{a: 1}")));
    assertGroupRoot(*solution, true);
}

TEST_F(StreamingGroupEligibilityTest, EligibleForLeadingProjection) {
    addIndex(fromjson("{a: 1}"));

    auto solution = planAggregate({fromjson("{$match: {a: {$gt: 0}}}"),
                                   fromjson("{$project: {_id: 0, a: 1}}"),
                                   fromjson("{$group: {_id: '$a', total: {$sum: '$a'}}}")},
                                  nonArray(fromjson("{a: 1}")));
    assertGroupRoot(*solution, true);
}

TEST_F(StreamingGroupEligibilityTest, IneligibleWhenKeyNotCoveredBySort) {
    addIndex(fromjson("{a: 1, b: 1}"));

    auto solution = planAggregate({fromjson("{$match: {a: {$gt: 0}}}"),
                                   fromjson("{$group: {_id: '$b', total: {$sum: '$b'}}}")},
                                  nonArray(fromjson("{a: 1, b: 1}")));
    assertGroupRoot(*solution, false);
}

TEST_F(StreamingGroupEligibilityTest, EligibilityDependsOnCandidatePlan) {
    addIndex(fromjson("{a: 1}"));
    addIndex(fromjson("{b: 1}"));

    planCandidates({fromjson("{$match: {a: {$gt: 0}, b: {$gt: 0}}}"),
                    fromjson("{$group: {_id: '$a', total: {$sum: '$b'}}}")},
                   nonArray(fromjson("{a: 1, b: 1}")));
    ASSERT_EQUALS(getNumSolutions(), 2U);
    const auto& group = checked_cast<const DocumentSourceGroup&>(*cq->cqPipeline().front());
    ASSERT_EQ(group.getNonArrayIdFields(), OrderedPathSet({"_id"}));

    StringMap<bool> eligibleByIndex;
    for (auto&& candidate : solns) {
        auto scansA = QueryPlannerTestLib::solutionMatches(
                          "{proj: {spec: {a: 1, b: 1, _id: 0}, node: {fetch: {node: {ixscan: "
                          "{pattern: {a: 1}}}}}}}",
                          candidate->root())
                          .isOK();
        auto solution = QueryPlanner::extendWithAggPipeline(
            *cq, std::move(candidate), {} /* secondaryCollInfos */);
        eligibleByIndex[scansA ? "a_1" : "b_1"] =
            checked_cast<const GroupNode&>(*solution->root()).eligibleForStreamingGroup;
    }
    ASSERT_EQ(eligibleByIndex.size(), 2U);
    ASSERT_TRUE(eligibleByIndex.at("a_1"));
    ASSERT_FALSE(eligibleByIndex.at("b_1"));
}

TEST_F(StreamingGroupEligibilityTest, IneligibleForEqualityOnKey) {
    addIndex(fromjson("{a: 1}"));

    auto solution = planAggregate(
        {fromjson("{$match: {a: 5}}"), fromjson("{$group: {_id: '$a', total: {$sum: '$a'}}}")},
        nonArray(fromjson("{a: 1}")));
    assertGroupRoot(*solution, false);
}

TEST_F(StreamingGroupEligibilityTest, IneligibleWhenProjectionOverwritesEqualityKey) {
    addIndex(fromjson("{a: 1}"));

    auto solution = planAggregate({fromjson("{$match: {a: 5}}"),
                                   fromjson("{$project: {_id: 0, a: '$c'}}"),
                                   fromjson("{$group: {_id: '$a', n: {$sum: 1}}}")},
                                  nonArray(fromjson("{a: 1, c: 1}")));
    assertGroupRoot(*solution, false);
    ASSERT_EQ(rootNonArrayIdFields(*solution), OrderedPathSet({"_id"}));
}

TEST_F(StreamingGroupEligibilityTest, IneligibleWhenProjectionRenamesArrayIntoKey) {
    addIndex(fromjson("{a: 1}"));

    auto solution = planAggregate({fromjson("{$match: {a: {$gt: 0}}}"),
                                   fromjson("{$project: {_id: 0, a: '$c'}}"),
                                   fromjson("{$group: {_id: '$a', n: {$sum: 1}}}")},
                                  nonArray(fromjson("{a: 1}")));
    assertGroupRoot(*solution, false);
    ASSERT_EQ(rootNonArrayIdFields(*solution), OrderedPathSet{});
}

TEST_F(StreamingGroupEligibilityTest, IneligibleForHashedIndex) {
    addIndex(fromjson("{a: 'hashed'}"));

    auto solution = planAggregate(
        {fromjson("{$match: {a: 5}}"), fromjson("{$group: {_id: '$a', total: {$sum: '$a'}}}")},
        nonArray(fromjson("{a: 1}")));
    assertGroupRoot(*solution, false);
    ASSERT_EQ(rootNonArrayIdFields(*solution), OrderedPathSet({"_id"}));
}

TEST_F(StreamingGroupEligibilityTest, EligibleForNonCoveredPlan) {
    addIndex(fromjson("{a: 1, b: 1}"));

    auto solution = planAggregate(
        {fromjson("{$match: {a: 5}}"), fromjson("{$group: {_id: '$b', total: {$sum: '$c'}}}")},
        nonArray(fromjson("{a: 1, b: 1}")));
    assertGroupRoot(*solution, true);
}

TEST_F(StreamingGroupEligibilityTest, EligibleForPartialIndex) {
    const auto partialFilterObj = fromjson("{a: {$gt: 0}}");
    auto partialFilter = parseMatchExpression(partialFilterObj);
    addIndex(fromjson("{a: 1}"), partialFilter.get());

    auto solution = planAggregate({fromjson("{$match: {a: {$gt: 0}}}"),
                                   fromjson("{$group: {_id: '$a', total: {$sum: '$a'}}}")},
                                  nonArray(fromjson("{a: 1}")));
    assertGroupRoot(*solution, true);
}

TEST_F(StreamingGroupEligibilityTest, EligibleForSparseIndex) {
    addIndex(fromjson("{a: 1}"), false /* multikey */, true /* sparse */);

    auto solution = planAggregate({fromjson("{$match: {a: {$gt: 0}}}"),
                                   fromjson("{$group: {_id: '$a', total: {$sum: '$a'}}}")},
                                  nonArray(fromjson("{a: 1}")));
    assertGroupRoot(*solution, true);
}

TEST_F(StreamingGroupEligibilityTest, EligibleForWildcardIndex) {
    addWildcardIndex(fromjson("{'$**': 1}"));

    auto solution = planAggregate({fromjson("{$match: {a: {$gt: 0}}}"),
                                   fromjson("{$group: {_id: '$a', total: {$sum: '$a'}}}")},
                                  nonArray(fromjson("{a: 1}")));
    assertGroupRoot(*solution, true);
}

TEST_F(StreamingGroupEligibilityTest, IneligibleForWildcardMultikeyPath) {
    addWildcardIndex(fromjson("{'$**': 1}"), {FieldRef("a")});

    auto solution = planAggregate({fromjson("{$match: {a: {$gt: 0}}}"),
                                   fromjson("{$group: {_id: '$a', total: {$sum: '$a'}}}")},
                                  nonArray(fromjson("{a: 1}")));
    assertGroupRoot(*solution, false);
}

TEST_F(StreamingGroupEligibilityTest, InclusionProjectionBelowEligibleGroupIsElided) {
    addIndex(fromjson("{a: 1, b: 1}"));

    auto solution = planAggregate(
        {fromjson("{$match: {a: 5}}"), fromjson("{$group: {_id: '$b', total: {$sum: '$c'}}}")},
        nonArray(fromjson("{a: 1, b: 1}")));
    assertGroupRoot(*solution, true);
    ASSERT_EQUALS(solution->root()->children[0]->getType(), StageType::STAGE_FETCH);
}

TEST_F(StreamingGroupEligibilityTest, EligibleForAnyAccumulator) {
    addIndex(fromjson("{a: 1}"));

    auto solution = planAggregate({fromjson("{$match: {a: {$gt: 0}}}"),
                                   fromjson("{$group: {_id: '$a', arr: {$push: '$a'}}}")},
                                  nonArray(fromjson("{a: 1}")));
    assertGroupRoot(*solution, true);
}

TEST_F(StreamingGroupEligibilityTest, EligibleForSingleMemberObjectId) {
    addIndex(fromjson("{a: 1}"));

    auto solution = planAggregate({fromjson("{$match: {a: {$gt: 0}}}"),
                                   fromjson("{$group: {_id: {x: '$a'}, total: {$sum: '$a'}}}")},
                                  nonArray(fromjson("{a: 1}")));
    assertGroupRoot(*solution, true);
}

TEST_F(StreamingGroupEligibilityTest, EligibleForCompoundKey) {
    addIndex(fromjson("{a: 1, b: 1, c: 1}"));

    auto solution =
        planAggregate({fromjson("{$match: {a: {$gt: 0}}}"),
                       fromjson("{$group: {_id: {x: '$a', y: '$b'}, total: {$sum: '$c'}}}")},
                      nonArray(fromjson("{a: 1, b: 1, c: 1}")));
    assertGroupRoot(*solution, true);
}

TEST_F(StreamingGroupEligibilityTest, EligibleForCompoundKeyCoveringWholeSort) {
    addIndex(fromjson("{a: 1, b: 1, c: 1}"));

    auto solution =
        planAggregate({fromjson("{$match: {a: {$gt: 0}}}"),
                       fromjson("{$group: {_id: {x: '$a', y: '$b', z: '$c'}, n: {$sum: 1}}}")},
                      nonArray(fromjson("{a: 1, b: 1, c: 1}")));
    assertGroupRoot(*solution, true);
}

TEST_F(StreamingGroupEligibilityTest, EligibleForCompoundKeyInAnyOrder) {
    addIndex(fromjson("{a: 1, b: 1, c: 1}"));

    auto solution =
        planAggregate({fromjson("{$match: {a: {$gt: 0}}}"),
                       fromjson("{$group: {_id: {y: '$b', x: '$a'}, total: {$sum: '$c'}}}")},
                      nonArray(fromjson("{a: 1, b: 1, c: 1}")));
    assertGroupRoot(*solution, true);
}

TEST_F(StreamingGroupEligibilityTest, EligibleForMixedDirections) {
    addIndex(fromjson("{a: 1, b: -1}"));

    auto solution = planAggregate({fromjson("{$match: {a: {$gt: 0}}}"),
                                   fromjson("{$group: {_id: {x: '$a', y: '$b'}, n: {$sum: 1}}}")},
                                  nonArray(fromjson("{a: 1, b: -1}")));
    assertGroupRoot(*solution, true);
}

TEST_F(StreamingGroupEligibilityTest, EligibleForDottedCompoundKey) {
    addIndex(fromjson("{'a.b': 1, c: 1}"));

    auto solution = planAggregate({fromjson("{$match: {'a.b': {$gt: 0}}}"),
                                   fromjson("{$group: {_id: {x: '$a.b', y: '$c'}, n: {$sum: 1}}}")},
                                  nonArray(fromjson("{'a.b': 1, c: 1}")));
    assertGroupRoot(*solution, true);
}

TEST_F(StreamingGroupEligibilityTest, EligibleForRepeatedPath) {
    addIndex(fromjson("{a: 1, b: 1}"));

    auto solution =
        planAggregate({fromjson("{$match: {a: {$gt: 0}}}"),
                       fromjson("{$group: {_id: {x: '$a', y: '$a'}, total: {$sum: '$b'}}}")},
                      nonArray(fromjson("{a: 1, b: 1}")));
    assertGroupRoot(*solution, true);
}

TEST_F(StreamingGroupEligibilityTest, EligibleForRepeatedPathInCompoundKey) {
    addIndex(fromjson("{a: 1, b: 1, c: 1}"));

    auto solution = planAggregate(
        {fromjson("{$match: {a: {$gt: 0}}}"),
         fromjson("{$group: {_id: {x: '$a', y: '$b', z: '$a'}, total: {$sum: '$c'}}}")},
        nonArray(fromjson("{a: 1, b: 1, c: 1}")));
    assertGroupRoot(*solution, true);
}

TEST_F(StreamingGroupEligibilityTest, EligibleForCompoundKeyAfterEqualityPrefix) {
    addIndex(fromjson("{a: 1, b: 1, c: 1}"));

    auto solution = planAggregate({fromjson("{$match: {a: 5}}"),
                                   fromjson("{$group: {_id: {x: '$b', y: '$c'}, n: {$sum: 1}}}")},
                                  nonArray(fromjson("{a: 1, b: 1, c: 1}")));
    assertGroupRoot(*solution, true);
}

TEST_F(StreamingGroupEligibilityTest, IneligibleWhenCompoundKeyIsNotSortPrefix) {
    addIndex(fromjson("{a: 1, b: 1, c: 1}"));

    auto solution =
        planAggregate({fromjson("{$match: {a: {$gt: 0}}}"),
                       fromjson("{$group: {_id: {x: '$a', y: '$c'}, total: {$sum: '$b'}}}")},
                      nonArray(fromjson("{a: 1, b: 1, c: 1}")));
    assertGroupRoot(*solution, false);
}

TEST_F(StreamingGroupEligibilityTest, IneligibleWhenCompoundKeyExceedsSort) {
    addIndex(fromjson("{a: 1}"));

    auto solution = planAggregate({fromjson("{$match: {a: {$gt: 0}}}"),
                                   fromjson("{$group: {_id: {x: '$a', y: '$b'}, n: {$sum: 1}}}")},
                                  nonArray(fromjson("{a: 1, b: 1}")));
    assertGroupRoot(*solution, false);
}

TEST_F(StreamingGroupEligibilityTest, IneligibleForEqualityBoundIdField) {
    addIndex(fromjson("{a: 1, b: 1, c: 1}"));

    auto solution = planAggregate({fromjson("{$match: {a: 5}}"),
                                   fromjson("{$group: {_id: {x: '$a', y: '$b'}, n: {$sum: 1}}}")},
                                  nonArray(fromjson("{a: 1, b: 1, c: 1}")));
    assertGroupRoot(*solution, false);
}

TEST_F(StreamingGroupEligibilityTest, IneligibleWhenProjectionRenamesConstantIntoCompoundKey) {
    addIndex(fromjson("{a: 1, b: 1, c: 1}"));

    auto solution = planAggregate({fromjson("{$match: {a: 5}}"),
                                   fromjson("{$project: {_id: 0, b: '$a', c: 1}}"),
                                   fromjson("{$group: {_id: {x: '$b', y: '$c'}, n: {$sum: 1}}}")},
                                  nonArray(fromjson("{a: 1, b: 1, c: 1}")));
    assertGroupRoot(*solution, false);
}

TEST_F(StreamingGroupEligibilityTest,
       IneligibleWhenProjectionOverwritesEqualityFieldInCompoundKey) {
    addIndex(fromjson("{a: 1, b: 1}"));

    auto solution = planAggregate({fromjson("{$match: {a: 5}}"),
                                   fromjson("{$project: {_id: 0, a: '$c', b: 1}}"),
                                   fromjson("{$group: {_id: {x: '$a', y: '$b'}, n: {$sum: 1}}}")},
                                  nonArray(fromjson("{a: 1, b: 1, c: 1}")));
    assertGroupRoot(*solution, false);
}

TEST_F(StreamingGroupEligibilityTest, IneligibleWhenCompoundKeyMemberMayBeArray) {
    addIndex(fromjson("{a: 1, b: 1}"));

    auto solution = planAggregate({fromjson("{$match: {a: {$gt: 0}}}"),
                                   fromjson("{$group: {_id: {x: '$a', y: '$c'}, n: {$sum: 1}}}")},
                                  nonArray(fromjson("{a: 1, b: 1}")));
    assertGroupRoot(*solution, false);
}

TEST_F(StreamingGroupEligibilityTest, IneligibleForComputedIdMember) {
    addIndex(fromjson("{a: 1, b: 1}"));

    auto solution =
        planAggregate({fromjson("{$match: {a: {$gt: 0}}}"),
                       fromjson("{$group: {_id: {x: '$a', y: {$add: ['$b', 1]}}, n: {$sum: 1}}}")},
                      nonArray(fromjson("{a: 1, b: 1}")));
    assertGroupRoot(*solution, false);
}

TEST_F(StreamingGroupEligibilityTest, IneligibleForNestedIdMember) {
    addIndex(fromjson("{a: 1, b: 1}"));

    auto solution =
        planAggregate({fromjson("{$match: {a: {$gt: 0}}}"),
                       fromjson("{$group: {_id: {x: '$a', y: {z: '$b'}}, n: {$sum: 1}}}")},
                      nonArray(fromjson("{a: 1, b: 1}")));
    assertGroupRoot(*solution, false);
}

TEST_F(StreamingGroupEligibilityTest, IneligibleForWholeDocumentIdMember) {
    addIndex(fromjson("{a: 1}"));

    auto solution =
        planAggregate({fromjson("{$match: {a: {$gt: 0}}}"),
                       fromjson("{$group: {_id: {x: '$a', y: '$$ROOT'}, n: {$sum: 1}}}")},
                      nonArray(fromjson("{a: 1}")));
    assertGroupRoot(*solution, false);
}

TEST_F(StreamingGroupEligibilityTest, IneligibleForArrayId) {
    addIndex(fromjson("{a: 1}"));

    auto solution = planAggregate({fromjson("{$match: {a: {$gt: 0}}}"),
                                   fromjson("{$group: {_id: ['$a'], total: {$sum: '$a'}}}")},
                                  nonArray(fromjson("{a: 1}")));
    assertGroupRoot(*solution, false);
}

TEST_F(StreamingGroupEligibilityTest, IneligibleForComputedId) {
    addIndex(fromjson("{a: 1}"));

    auto solution =
        planAggregate({fromjson("{$match: {a: {$gt: 0}}}"),
                       fromjson("{$group: {_id: {$add: ['$a', 1]}, total: {$sum: '$a'}}}")},
                      nonArray(fromjson("{a: 1}")));
    assertGroupRoot(*solution, false);
}

TEST_F(StreamingGroupEligibilityTest, IneligibleWhenKeyMayBeArray) {
    addIndex(fromjson("{a: 1}"));

    auto solution = planAggregate({fromjson("{$match: {a: {$gt: 0}}}"),
                                   fromjson("{$group: {_id: '$a', total: {$sum: '$a'}}}")},
                                  makePathArrayness(fromjson("{a: 1}"), MultikeyPaths{{0}}));
    assertGroupRoot(*solution, false);
    ASSERT_EQ(rootNonArrayIdFields(*solution), OrderedPathSet{});
}

TEST_F(StreamingGroupEligibilityTest, IneligibleForNonSimpleCollation) {
    CollatorInterfaceMock collator(CollatorInterfaceMock::MockType::kReverseString);
    addIndex(fromjson("{a: 1}"), &collator);

    auto solution = planAggregate(
        {fromjson("{$match: {a: {$gt: 'foo'}}}"), fromjson("{$group: {_id: '$a'}}")},
        nonArray(fromjson("{a: 1}")),
        std::make_unique<CollatorInterfaceMock>(CollatorInterfaceMock::MockType::kReverseString));
    assertGroupRoot(*solution, false);
}

TEST_F(StreamingGroupEligibilityTest, IneligibleForWholeDocumentId) {
    addIndex(fromjson("{a: 1}"));

    auto solution =
        planAggregate({fromjson("{$match: {a: {$gt: 0}}}"), fromjson("{$group: {_id: '$$ROOT'}}")},
                      nonArray(fromjson("{a: 1}")));
    assertGroupRoot(*solution, false);
}

TEST_F(StreamingGroupEligibilityTest, IneligibleWhenNotFirstPushedDownStage) {
    unittest::ServerParameterGuard nonLeadingMatch{"featureFlagSbeNonLeadingMatch", true};
    addIndex(fromjson("{a: 1}"));

    auto solution = planAggregate({fromjson("{$match: {a: {$gt: 0}}}"),
                                   fromjson("{$limit: 10}"),
                                   fromjson("{$match: {b: 1}}"),
                                   fromjson("{$group: {_id: '$a', total: {$sum: '$a'}}}")},
                                  nonArray(fromjson("{a: 1}")));
    assertGroupRoot(*solution, false);
    ASSERT_EQ(rootNonArrayIdFields(*solution), OrderedPathSet({"_id"}));
    ASSERT_EQUALS(solution->root()->children[0]->getType(), StageType::STAGE_MATCH);
}

TEST_F(StreamingGroupEligibilityTest, IneligibleForTimeSeries) {
    addIndex(fromjson("{a: 1}"));

    auto unpackStage = make_intrusive<DocumentSourceInternalUnpackBucket>(
        expCtx,
        timeseries::BucketUnpacker{timeseries::BucketSpec(
            "time", boost::none, {"a"}, timeseries::BucketSpec::Behavior::kInclude)},
        3600 /* bucketMaxSpanSeconds */);
    auto pipeline = buildTestPipeline({fromjson("{$group: {_id: '$a', total: {$sum: '$a'}}}")});
    checked_cast<DocumentSourceGroup&>(*pipeline->getSources().front())
        .setNonArrayIdFields({"_id"});
    auto stages = makeInnerPipelineStages(*pipeline);
    stages.insert(stages.begin(), unpackStage);

    runQueryWithPipeline(fromjson("{a: {$gt: 0}}"), std::move(stages));
    ASSERT_EQUALS(getNumSolutions(), 1U);

    auto solution =
        QueryPlanner::extendWithAggPipeline(*cq, std::move(solns[0]), {} /* secondaryCollInfos */);
    assertGroupRoot(*solution, false);
}

}  //  namespace
