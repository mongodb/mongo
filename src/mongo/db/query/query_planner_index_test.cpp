// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/json.h"
#include "mongo/db/index/multikey_paths.h"
#include "mongo/db/index/wildcard_key_generator.h"
#include "mongo/db/index_names.h"
#include "mongo/db/matcher/expression_always_boolean.h"
#include "mongo/db/query/collation/collator_interface_mock.h"
#include "mongo/db/query/compiler/physical_model/query_solution/query_solution.h"
#include "mongo/db/query/query_knobs/query_knob_configuration_test_util.h"
#include "mongo/db/query/query_optimization_knobs_gen.h"
#include "mongo/db/query/query_planner_test_fixture.h"
#include "mongo/platform/atomic.h"
#include "mongo/unittest/unittest.h"

#include <cstddef>
#include <string_view>

namespace mongo {
namespace {
using namespace std::literals::string_view_literals;


TEST_F(QueryPlannerTest, PlannerUsesCoveredIxscanForCountWhenIndexSatisfiesQuery) {
    params.mainCollectionInfo.options = QueryPlannerParams::DEFAULT;
    setIsCountLike();
    addIndex(BSON("x" << 1));
    runQuery(BSON("x" << 5));
    ASSERT_EQUALS(getNumSolutions(), 1U);
    assertSolutionExists(
        "{count_scan: {pattern: {x: 1}, startKey: [5], endKey: [5], startKeyInclusive: true, "
        "endKeyInclusive: true}}");
}

TEST_F(QueryPlannerTest, PlannerAddsFetchToIxscanForCountWhenFetchFilterNonempty) {
    params.mainCollectionInfo.options = QueryPlannerParams::DEFAULT;
    setIsCountLike();
    addIndex(BSON("x" << 1));
    runQuery(BSON("y" << 3 << "x" << 5));
    ASSERT_EQUALS(getNumSolutions(), 1U);
    assertSolutionExists(
        "{fetch: {filter: {y: 3}, node: {ixscan: "
        "{pattern: {x: 1}, bounds: {x: [[5,5,true,true]]}}}}}");
}

TEST_F(QueryPlannerTest, PlannerUsesCoveredIxscanForCountWhenIndexSatisfiesNullQuery) {
    params.mainCollectionInfo.options = QueryPlannerParams::DEFAULT;
    setIsCountLike();
    addIndex(BSON("x" << 1));
    runQuery(fromjson("{x: null}"));
    ASSERT_EQUALS(getNumSolutions(), 1U);
    assertSolutionExists(
        "{count_scan: {pattern: {x: 1}, startKey: [null], endKey: [null], startKeyInclusive: true, "
        "endKeyInclusive: true}}");
}

TEST_F(QueryPlannerTest, PlannerUsesCoveredIxscanWhenIndexSatisfiesNullAndOtherQuery) {
    params.mainCollectionInfo.options = QueryPlannerParams::DEFAULT;
    setIsCountLike();
    addIndex(BSON("x" << 1));
    runQuery(fromjson("{x: {$in: [null, 2]}}"));
    ASSERT_EQUALS(getNumSolutions(), 1U);
    assertSolutionExists(
        "{ixscan: {pattern: {x: 1}, bounds: "
        "{x: [[null,null,true,true], [2, 2, true, true]]}}}");
}

TEST_F(QueryPlannerTest, PlannerUsesCoveredIxscanCountWhenMultikeyIndexSatisfiesNullQuery) {
    params.mainCollectionInfo.options = QueryPlannerParams::DEFAULT;
    setIsCountLike();
    MultikeyPaths multikeyPaths{{0U}};
    addIndex(fromjson("{x: 1}"), multikeyPaths);
    runQuery(fromjson("{x: null}"));
    ASSERT_EQUALS(getNumSolutions(), 1U);
    assertSolutionExists(
        "{count_scan: {pattern: {x: 1}, startKey: [null], endKey: [null], startKeyInclusive: true, "
        "endKeyInclusive: true}}");
}

TEST_F(QueryPlannerTest, PlannerAddsFetchWhenMultikeyIndexSatisfiesDottedNullQuery) {
    params.mainCollectionInfo.options = QueryPlannerParams::DEFAULT;
    setIsCountLike();
    MultikeyPaths multikeyPaths{{0U}};
    addIndex(fromjson("{'x.y': 1}"), multikeyPaths);
    runQuery(fromjson("{'x.y': null}"));
    ASSERT_EQUALS(getNumSolutions(), 1U);
    assertSolutionExists(
        "{fetch: {filter: {'x.y': null}, node: {ixscan: {pattern: {'x.y': 1}, bounds: {'x.y': "
        "[[null,null,true,true]]}}}}}");
}

TEST_F(QueryPlannerTest, PlannerAddsFetchForCountWhenMultikeyIndexSatisfiesNullEmptyQuery) {
    params.mainCollectionInfo.options = QueryPlannerParams::DEFAULT;
    setIsCountLike();
    MultikeyPaths multikeyPaths{{0U}};
    addIndex(fromjson("{x: 1}"), multikeyPaths);
    runQuery(fromjson("{x: {$in: [null, []]}}"));
    ASSERT_EQUALS(getNumSolutions(), 1U);
    assertSolutionExists(
        "{fetch: {filter: {x: {$in: [null, []]}}, node: {ixscan: {pattern: {x: 1}, bounds: "
        "{x: [[undefined,undefined,true,true], [null,null,true,true], [[], [], true, true]]}}}}}");
}

TEST_F(QueryPlannerTest, PlannerAddsFetchWhenMultikeyIndexSatisfiesNullEmptyAndOtherQuery) {
    params.mainCollectionInfo.options = QueryPlannerParams::DEFAULT;
    setIsCountLike();
    MultikeyPaths multikeyPaths{{0U}};
    addIndex(fromjson("{x: 1}"), multikeyPaths);
    runQuery(fromjson("{x: {$in: [null, [], 2]}}"));
    ASSERT_EQUALS(getNumSolutions(), 1U);
    assertSolutionExists(
        "{fetch: {filter: {x: {$in: [null, [], 2]}}, node: {ixscan: {pattern: {x: 1}, bounds: "
        "{x: [[undefined,undefined,true,true], [null,null,true,true], [2, 2, true, true], [[], [], "
        "true, true]]}}}}}");
}

TEST_F(QueryPlannerTest, PlannerUsesCoveredIxscanWhenMultikeyIndexSatisfiesNullAndOtherQuery) {
    params.mainCollectionInfo.options = QueryPlannerParams::DEFAULT;
    setIsCountLike();
    MultikeyPaths multikeyPaths{{0U}};
    addIndex(fromjson("{x: 1}"), multikeyPaths);
    runQuery(fromjson("{x: {$in: [null, 2]}}"));
    ASSERT_EQUALS(getNumSolutions(), 1U);
    assertSolutionExists(
        "{ixscan: {pattern: {x: 1}, bounds: "
        "{x: [[null,null,true,true], [2, 2, true, true]]}}}");
}

TEST_F(QueryPlannerTest, PlannerUsesCoveredIxscanFindWhenIndexSatisfiesNullQuery) {
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(fromjson("{x: 1, _id: 1}"));
    runQuerySortProj(fromjson("{x: null}"), BSONObj(), fromjson("{_id: 1}"));
    ASSERT_EQUALS(getNumSolutions(), 1U);
    assertSolutionExists(
        "{proj: {spec: {_id: 1}, node:"
        "{ixscan: {pattern: {x: 1, _id: 1}, bounds: "
        "{x: [[null,null,true,true]]}}}}}");
}

TEST_F(QueryPlannerTest, PlannerAddsFetchForFindWhenMultikeyIndexSatisfiesNullQuery) {
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    MultikeyPaths multikeyPaths{{0U}, MultikeyComponents{}};
    addIndex(fromjson("{x: 1, _id: 1}"), multikeyPaths);
    runQuerySortProj(fromjson("{x: null}"), BSONObj(), fromjson("{_id: 1}"));
    ASSERT_EQUALS(getNumSolutions(), 1U);
    assertSolutionExists(
        "{proj: {spec: {_id: 1}, node: {ixscan: {pattern: {x: 1, _id: 1}, bounds: "
        "{x: [[null,null,true,true]]}}}}}");
}

TEST_F(QueryPlannerTest, PlannerAddsFetchFindWhenMultikeyIndexSatisfiesNullEmptyQuery) {
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    MultikeyPaths multikeyPaths{{0U}, MultikeyComponents{}};
    addIndex(fromjson("{x: 1, _id: 1}"), multikeyPaths);
    runQuerySortProj(fromjson("{x: {$in: [null, []]}}"), BSONObj(), fromjson("{_id: 1}"));
    ASSERT_EQUALS(getNumSolutions(), 1U);
    assertSolutionExists(
        "{proj: {spec: {_id: 1}, node:"
        "{fetch: {filter: {x: {$in: [null, []]}}, node: {ixscan: {pattern: {x: 1, _id: 1}, bounds: "
        "{x: [[undefined,undefined,true,true],[null,null,true,true], [[], [], true, true]]}}}}}}}");
}

TEST_F(QueryPlannerTest,
       PlannerUsesCoveredIxscanForFindWhenMultikeyIndexSatisfiesNullAndOtherQuery) {
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    MultikeyPaths multikeyPaths{{0U}, MultikeyComponents{}};
    addIndex(fromjson("{x: 1, _id: 1}"), multikeyPaths);
    runQuerySortProj(fromjson("{x: {$in: [null, 2]}}"), BSONObj(), fromjson("{_id: 1}"));
    ASSERT_EQUALS(getNumSolutions(), 1U);
    assertSolutionExists(
        "{proj: {spec: {_id: 1}, node:"
        "{ixscan: {pattern: {x: 1, _id: 1}, bounds: "
        "{x: [[null,null,true,true], [2, 2, true, true]]}}}}}");
}

//
// Sparse indices, SERVER-8067
// Each index in this block of tests is sparse.
//

TEST_F(QueryPlannerTest, SparseIndexIgnoreForSort) {
    addIndex(fromjson("{a: 1}"), false, true);
    runQuerySortProj(BSONObj(), fromjson("{a: 1}"), BSONObj());

    assertNumSolutions(1U);
    assertSolutionExists(
        "{sort: {pattern: {a: 1}, limit: 0, type: 'simple', node: "
        "{cscan: {dir: 1}}}}");
}

TEST_F(QueryPlannerTest, SparseIndexHintForSort) {
    addIndex(fromjson("{a: 1}"), false, true);
    runQuerySortHint(BSONObj(), fromjson("{a: 1}"), fromjson("{a: 1}"));

    assertNumSolutions(1U);
    assertSolutionExists(
        "{fetch: {filter: null, node: {ixscan: "
        "{filter: null, pattern: {a: 1}}}}}");
}

TEST_F(QueryPlannerTest, SparseIndexPreferCompoundIndexForSort) {
    addIndex(fromjson("{a: 1}"), false, true);
    addIndex(fromjson("{a: 1, b: 1}"));
    runQuerySortProj(BSONObj(), fromjson("{a: 1}"), BSONObj());

    assertNumSolutions(2U);
    assertSolutionExists(
        "{sort: {pattern: {a: 1}, limit: 0, type: 'simple', node:"
        "{cscan: {dir: 1}}}}");
    assertSolutionExists(
        "{fetch: {filter: null, node: {ixscan: "
        "{filter: null, pattern: {a: 1, b: 1}}}}}");
}

TEST_F(QueryPlannerTest, SparseIndexForQuery) {
    addIndex(fromjson("{a: 1}"), false, true);
    runQuerySortProj(fromjson("{a: 1}"), BSONObj(), BSONObj());

    assertNumSolutions(2U);
    assertSolutionExists("{cscan: {dir: 1, filter: {a: 1}}}");
    assertSolutionExists(
        "{fetch: {filter: null, node: {ixscan: "
        "{filter: null, pattern: {a: 1}}}}}");
}

TEST_F(QueryPlannerTest, ExprEqCannotUseSparseIndex) {
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(fromjson("{a: 1}"), false, true);
    runQuery(fromjson("{a: {$_internalExprEq: 1}}"));

    assertHasOnlyCollscan();
}

TEST_F(QueryPlannerTest, ExprEqCannotUseSparseIndexForEqualityToNull) {
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(fromjson("{a: 1}"), false, true);
    runQuery(fromjson("{a: {$_internalExprEq: null}}"));

    assertHasOnlyCollscan();
}

TEST_F(QueryPlannerTest, NegationCannotUseSparseIndex) {
    // Sparse indexes can't support negation queries because they are sparse, and {a: {$ne: 5}}
    // will match documents which don't have an "a" field.
    addIndex(fromjson("{a: 1}"),
             false,  // multikey
             /*sparse=*/true);
    runQuery(fromjson("{a: {$ne: 5}}"));
    assertHasOnlyCollscan();

    runQuery(fromjson("{a: {$not: {$gt: 3, $lt: 5}}}"));
    assertHasOnlyCollscan();
}

TEST_F(QueryPlannerTest, NegationInElemMatchDoesNotUseSparseIndex) {
    // Logically, there's no reason a sparse index could not support a negation inside a
    // "$elemMatch value", but it is not something we've implemented.
    addIndex(fromjson("{a: 1}"),
             true,  // multikey
             /*sparse=*/true);
    runQuery(fromjson("{a: {$elemMatch: {$ne: 5}}}"));
    assertHasOnlyCollscan();

    runQuery(fromjson("{a: {$elemMatch: {$not: {$gt: 3, $lt: 5}}}}"));
    assertHasOnlyCollscan();
}

TEST_F(QueryPlannerTest, NinListWithOnlyNullAndEmptyArrayShouldUseMultikeyIndex) {
    params.mainCollectionInfo.options = QueryPlannerParams::NO_TABLE_SCAN;
    // Use a multikey index.
    addIndex(fromjson("{a: 1}"), true);
    runQuery(fromjson("{a: { $nin: [[], null] }}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{fetch: {filter: {a: {$not: {$in: [null, []]}}}, node: {ixscan: "
        "{pattern: {a: 1}, bounds: "
        "{a: ["
        "['MinKey', null, true, false],"
        "[null, [], false, false],"
        "[[], 'MaxKey', false, true]"
        "]}}}}}");
}

TEST_F(QueryPlannerTest, NinListWithOnlyNullAndEmptyArrayShouldUseIndex) {
    params.mainCollectionInfo.options = QueryPlannerParams::NO_TABLE_SCAN;
    // Use an index which is not multikey.
    addIndex(fromjson("{a: 1}"));
    runQuery(fromjson("{a: { $nin: [[], null] }}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{fetch: {node: {ixscan: "
        "{pattern: {a: 1}, bounds: "
        "{a: ["
        "['MinKey', null, true, false],"
        "[null, [], false, false],"
        "[[], 'MaxKey', false, true]"
        "]}}}}}");
}

TEST_F(QueryPlannerTest, NinListWithNullShouldNotUseIndex) {
    addIndex(fromjson("{a: 1}"), true);
    runQuery(fromjson("{a: { $nin: [null] }}"));
    assertHasOnlyCollscan();
}

TEST_F(QueryPlannerTest, NinListWithRegexCannotUseIndex) {
    addIndex(fromjson("{a: 1}"), true);
    // This matches the [[], null] pattern but also has a regex.
    runQuery(fromjson("{a: { $nin: [[], null, /abc/] }}"));
    assertHasOnlyCollscan();
}

TEST_F(QueryPlannerTest, NinListWithNonEmptyArrayShouldNotUseIndex) {
    addIndex(fromjson("{a: 1}"), true);
    runQuery(fromjson("{a: { $nin: [[], [1]] }}"));
    assertHasOnlyCollscan();
}

TEST_F(QueryPlannerTest, NotLtEmptyArrayShouldNotUseIndex) {
    addIndex(fromjson("{a: 1}"), true);
    runQuery(fromjson("{a: { $not: { $lt: [] } } }"));
    assertHasOnlyCollscan();
}

TEST_F(QueryPlannerTest, SparseIndexCannotSupportEqualsNull) {
    addIndex(BSON("i" << 1),
             false,  // multikey
             /*sparse=*/true);

    runQuery(fromjson("{i: {$eq: null}}"));
    assertHasOnlyCollscan();

    runQuery(fromjson("{i: {$gte: null}}"));
    assertHasOnlyCollscan();

    runQuery(fromjson("{i: {$lte: null}}"));
    assertHasOnlyCollscan();
}

TEST_F(QueryPlannerTest, PlannerCanUseIndexesWithSameKeyButDifferentSparseProperty) {
    // Create two indexes on the same key pattern; one sparse, the other non-sparse. This is
    // permitted because the 'sparse' property is part of the index signature.
    addIndex(fromjson("{a: 1}"), /*multikey=*/false, /*sparse=*/false);
    addIndex(fromjson("{a: 1}"), "a_sparse", /*multikey=*/false, /*sparse=*/true, /*unique=*/false);

    runQuery(fromjson("{a: 1}"));

    // Plan #1: FETCH > IXSCAN with a_1 index.
    // Plan #2: FETCH > IXSCAN with a_sparse index.
    // Plan #3: COLLSCAN with filter a == 1.
    assertNumSolutions(3U);

    // There must be a solution that uses the sparse index "a_sparse".
    assertSolutionExists("{fetch: {node: {ixscan: {name: \"a_sparse\"}}}}");
}

TEST_F(QueryPlannerTest, PlannerCanUseIndexesWithSameKeyButDifferentUniqueProperty) {
    // Create two indexes on the same key pattern; one unique, the other non-unique. This is
    // permitted because the 'unique' property is part of the index signature.
    addIndex(fromjson("{a: 1}"), /*multikey=*/false, /*sparse=*/false, /*unique=*/false);
    addIndex(fromjson("{a: 1}"), "a_unique", /*multikey=*/false, /*sparse=*/false, /*unique=*/true);

    runQuery(fromjson("{a: 1}"));

    // Plan #1: FETCH > IXSCAN with a_1 index.
    // Plan #2: FETCH > IXSCAN with a_unique index.
    // Plan #3: COLLSCAN with filter a == 1.
    assertNumSolutions(3U);

    // There must be a solution that uses the unique index "a_unique".
    assertSolutionExists("{fetch: {node: {ixscan: {name: \"a_unique\"}}}}");
}

//
// indexFilterApplied
// Check that index filter flag is passed from planner params
// to generated query solution.
//

TEST_F(QueryPlannerTest, IndexFilterAppliedDefault) {
    addIndex(BSON("x" << 1));

    runQuery(BSON("x" << 5));

    ASSERT_EQUALS(getNumSolutions(), 2U);
    assertSolutionExists("{cscan: {dir: 1, filter: {x: 5}}}");
    assertSolutionExists("{fetch: {filter: null, node: {ixscan: {pattern: {x: 1}}}}}");

    // Check indexFilterApplied in query solutions;
    for (auto it = solns.begin(); it != solns.end(); ++it) {
        QuerySolution* soln = it->get();
        ASSERT_FALSE(soln->indexFilterApplied);
    }
}

TEST_F(QueryPlannerTest, IndexFilterAppliedTrue) {
    params.indexFiltersApplied = true;

    addIndex(BSON("x" << 1));

    runQuery(BSON("x" << 5));

    ASSERT_EQUALS(getNumSolutions(), 2U);
    assertSolutionExists("{cscan: {dir: 1, filter: {x: 5}}}");
    assertSolutionExists("{fetch: {filter: null, node: {ixscan: {pattern: {x: 1}}}}}");

    // Check indexFilterApplied in query solutions;
    for (auto it = solns.begin(); it != solns.end(); ++it) {
        QuerySolution* soln = it->get();
        ASSERT_EQUALS(params.indexFiltersApplied, soln->indexFilterApplied);
    }
}


//
// Covering
//

TEST_F(QueryPlannerTest, BasicCovering) {
    addIndex(BSON("x" << 1));
    // query, sort, proj
    runQuerySortProj(fromjson("{ x : {$gt: 1}}"), BSONObj(), fromjson("{_id: 0, x: 1}"));

    ASSERT_EQUALS(getNumSolutions(), 2U);
    assertSolutionExists(
        "{proj: {spec: {_id: 0, x: 1}, node: {ixscan: "
        "{filter: null, pattern: {x: 1}}}}}");
    assertSolutionExists(
        "{proj: {spec: {_id: 0, x: 1}, node: "
        "{cscan: {dir: 1, filter: {x:{$gt:1}}}}}}");
}

TEST_F(QueryPlannerTest, DottedFieldCovering) {
    addIndex(BSON("a.b" << 1));
    runQuerySortProj(fromjson("{'a.b': 5}"), BSONObj(), fromjson("{_id: 0, 'a.b': 1}"));

    ASSERT_EQUALS(getNumSolutions(), 2U);
    assertSolutionExists(
        "{proj: {spec: {_id: 0, 'a.b': 1}, node: "
        "{cscan: {dir: 1, filter: {'a.b': 5}}}}}");
    assertSolutionExists(
        "{proj: {spec: {_id: 0, 'a.b': 1}, node: {ixscan: {filter: null, pattern: {'a.b': 1},"
        "bounds: {'a.b': [[5,5,true,true]]}}}}}");
}

TEST_F(QueryPlannerTest, IdCovering) {
    runQuerySortProj(fromjson("{_id: {$gt: 10}}"), BSONObj(), fromjson("{_id: 1}"));

    ASSERT_EQUALS(getNumSolutions(), 2U);
    assertSolutionExists(
        "{proj: {spec: {_id: 1}, node: "
        "{cscan: {dir: 1, filter: {_id: {$gt: 10}}}}}}");
    assertSolutionExists(
        "{proj: {spec: {_id: 1}, node: {ixscan: "
        "{filter: null, pattern: {_id: 1}}}}}");
}

TEST_F(QueryPlannerTest, ProjNonCovering) {
    addIndex(BSON("x" << 1));
    runQuerySortProj(fromjson("{ x : {$gt: 1}}"), BSONObj(), fromjson("{x: 1}"));

    ASSERT_EQUALS(getNumSolutions(), 2U);
    assertSolutionExists(
        "{proj: {spec: {x: 1}, node: {cscan: "
        "{dir: 1, filter: {x: {$gt: 1}}}}}}");
    assertSolutionExists(
        "{proj: {spec: {x: 1}, node: {fetch: {filter: null, node: "
        "{ixscan: {filter: null, pattern: {x: 1}}}}}}}");
}


//
// Basic compound
//

TEST_F(QueryPlannerTest, BasicCompound) {
    addIndex(BSON("x" << 1 << "y" << 1));
    runQuery(fromjson("{ x : 5, y: 10}"));

    ASSERT_EQUALS(getNumSolutions(), 2U);
    assertSolutionExists("{cscan: {dir: 1}}");
    assertSolutionExists(
        "{fetch: {filter: null, node: {ixscan: "
        "{filter: null, pattern: {x: 1, y: 1}}}}}");
}

TEST_F(QueryPlannerTest, CompoundMissingField) {
    addIndex(BSON("x" << 1 << "y" << 1 << "z" << 1));
    runQuery(fromjson("{ x : 5, z: 10}"));

    ASSERT_EQUALS(getNumSolutions(), 2U);
    assertSolutionExists("{cscan: {dir: 1}}");
    assertSolutionExists(
        "{fetch: {filter: null, node: "
        "{ixscan: {filter: null, pattern: {x: 1, y: 1, z: 1}}}}}");
}

TEST_F(QueryPlannerTest, CompoundFieldsOrder) {
    addIndex(BSON("x" << 1 << "y" << 1 << "z" << 1));
    runQuery(fromjson("{ x : 5, z: 10, y:1}"));

    ASSERT_EQUALS(getNumSolutions(), 2U);
    assertSolutionExists("{cscan: {dir: 1}}");
    assertSolutionExists(
        "{fetch: {filter: null, node: {ixscan: "
        "{filter: null, pattern: {x: 1, y: 1, z: 1}}}}}");
}

TEST_F(QueryPlannerTest, CantUseCompound) {
    addIndex(BSON("x" << 1 << "y" << 1));
    runQuery(fromjson("{ y: 10}"));

    ASSERT_EQUALS(getNumSolutions(), 1U);
    assertSolutionExists("{cscan: {dir: 1, filter: {y: 10}}}");
}


//
// Multikey indices
//

//
// Index bounds related tests
//

TEST_F(QueryPlannerTest, CompoundIndexBoundsLastFieldMissing) {
    addIndex(BSON("a" << 1 << "b" << 1 << "c" << 1));
    runQuery(fromjson("{a: 5, b: {$gt: 7}}"));

    assertNumSolutions(2U);
    assertSolutionExists("{cscan: {dir: 1}}");
    assertSolutionExists(
        "{fetch: {node: {ixscan: {pattern: {a: 1, b: 1, c: 1}, bounds: "
        "{a: [[5,5,true,true]], b: [[7,Infinity,false,true]], "
        " c: [['MinKey','MaxKey',true,true]]}}}}}");
}

TEST_F(QueryPlannerTest, CompoundIndexBoundsMiddleFieldMissing) {
    addIndex(BSON("a" << 1 << "b" << 1 << "c" << 1));
    runQuery(fromjson("{a: 1, c: {$lt: 3}}"));

    assertNumSolutions(2U);
    assertSolutionExists("{cscan: {dir: 1}}");
    assertSolutionExists(
        "{fetch: {node: {ixscan: {pattern: {a: 1, b: 1, c: 1}, bounds: "
        "{a: [[1,1,true,true]], b: [['MinKey','MaxKey',true,true]], "
        " c: [[-Infinity,3,true,false]]}}}}}");
}

TEST_F(QueryPlannerTest, CompoundIndexBoundsRangeAndEquality) {
    addIndex(BSON("a" << 1 << "b" << 1));
    runQuery(fromjson("{a: {$gt: 8}, b: 6}"));

    assertNumSolutions(2U);
    assertSolutionExists("{cscan: {dir: 1}}");
    assertSolutionExists(
        "{fetch: {node: {ixscan: {pattern: {a: 1, b: 1}, bounds: "
        "{a: [[8,Infinity,false,true]], b:[[6,6,true,true]]}}}}}");
}

TEST_F(QueryPlannerTest, CompoundIndexBoundsEqualityThenIn) {
    addIndex(BSON("a" << 1 << "b" << 1));
    runQuery(fromjson("{a: 5, b: {$in: [2,6,11]}}"));

    assertNumSolutions(2U);
    assertSolutionExists("{cscan: {dir: 1}}");
    assertSolutionExists(
        "{fetch: {filter: null, node: {ixscan: {filter: null, pattern: "
        "{a: 1, b: 1}, bounds: {a: [[5,5,true,true]], "
        "b:[[2,2,true,true],[6,6,true,true],[11,11,true,true]]}}}}}");
}

TEST_F(QueryPlannerTest, CompoundIndexBoundsStringBounds) {
    addIndex(BSON("a" << 1 << "b" << 1));
    runQuery(fromjson("{a: {$gt: 'foo'}, b: {$gte: 'bar'}}"));

    assertNumSolutions(2U);
    assertSolutionExists("{cscan: {dir: 1}}");
    assertSolutionExists(
        "{fetch: {filter: null, node: {ixscan: {filter: null, pattern: "
        "{a: 1, b: 1}, bounds: {a: [['foo',{},false,false]], "
        "b:[['bar',{},true,false]]}}}}}");
}

TEST_F(QueryPlannerTest, CompoundIndexBoundsNotEqualsNull) {
    addIndex(BSON("a" << 1 << "b" << 1));
    runQuery(fromjson("{a: {$gt: 'foo'}, b: {$ne: null}}"));

    assertNumSolutions(2U);
    assertSolutionExists("{cscan: {dir: 1}}");
    assertSolutionExists(
        "{fetch: {filter: null, node: {ixscan: {filter: null, pattern: "
        "{a: 1, b: 1}, bounds: {a: [['foo',{},false,false]], "
        "b:[['MinKey',null,true,false],[null,'MaxKey',false,true]]}}}}}");
}

TEST_F(QueryPlannerTest, CompoundIndexBoundsDottedNotEqualsNull) {
    addIndex(BSON("a.b" << 1 << "c.d" << 1));
    runQuery(fromjson("{'a.b': {$gt: 'foo'}, 'c.d': {$ne: null}}"));

    assertNumSolutions(2U);
    assertSolutionExists("{cscan: {dir: 1}}");
    assertSolutionExists(
        "{fetch: {filter: null, node: {ixscan: {filter: null, pattern: "
        "{'a.b': 1, 'c.d': 1}, bounds: {'a.b': [['foo',{},false,false]], "
        "'c.d':[['MinKey',null,true,false],[null,'MaxKey',false,true]]}}}}}");
}

TEST_F(QueryPlannerTest, CompoundIndexBoundsDottedNotEqualsNullWithProjection) {
    addIndex(BSON("a.b" << 1 << "c.d" << 1));
    runQuerySortProj(fromjson("{'a.b': {$gt: 'foo'}, 'c.d': {$ne: null}}"),
                     BSONObj(),
                     fromjson("{_id: 0, 'c.d': 1}"));

    assertNumSolutions(2U);
    assertSolutionExists("{proj: {spec: {_id: 0, 'c.d': 1}, node: {cscan: {dir: 1}}}}");
    assertSolutionExists(
        "{proj: {spec: {_id: 0, 'c.d': 1}, node: {"
        "  ixscan: {filter: null, pattern: {'a.b': 1, 'c.d': 1}, bounds: {"
        "    'a.b': [['foo',{},false,false]], "
        "    'c.d':[['MinKey',null,true,false],[null,'MaxKey',false,true]]"
        "}}}}}");
}

TEST_F(QueryPlannerTest, IndexBoundsAndWithNestedOr) {
    addIndex(BSON("a" << 1));
    runQuery(fromjson("{$and: [{a: 1, $or: [{a: 2}, {a: 3}]}]}"));

    // Given that the index over 'a' isn't multikey, we ideally won't generate any solutions
    // since we know the query describes an empty set if 'a' isn't multikey.  Any solutions
    // below are "this is how it currently works" instead of "this is how it should work."

    // It's kind of iffy to look for indexed solutions so we don't...
    size_t matches = 0;
    matches += numSolutionMatches("{cscan: {dir: 1, filter: {$or: [{a: 2, a:1}, {a: 3, a:1}]}}}");
    matches +=
        numSolutionMatches("{cscan: {dir: 1, filter: {$and: [{a: {$in: [2, 3]}}, {a: 1}]}}}");
    ASSERT_GREATER_THAN_OR_EQUALS(matches, 1U);
}

TEST_F(QueryPlannerTest, IndexBoundsIndexedSort) {
    addIndex(BSON("a" << 1));
    runQuerySortProj(fromjson("{$or: [{a: 1}, {a: 2}]}"), BSON("a" << 1), BSONObj());

    assertNumSolutions(2U);
    assertSolutionExists(
        "{sort: {pattern: {a:1}, limit: 0, type: 'simple', node: "
        "{cscan: {filter: {a: {$in: [1,2]}}, dir: 1}}}}");
    assertSolutionExists(
        "{fetch: {filter: null, node: {ixscan: {filter: null, "
        "pattern: {a:1}, bounds: {a: [[1,1,true,true], [2,2,true,true]]}}}}}");
}

TEST_F(QueryPlannerTest, IndexBoundsUnindexedSort) {
    addIndex(BSON("a" << 1));
    runQuerySortProj(fromjson("{$or: [{a: 1}, {a: 2}]}"), BSON("b" << 1), BSONObj());

    assertNumSolutions(2U);
    assertSolutionExists(
        "{sort: {pattern: {b:1}, limit: 0, type: 'simple', node: "
        "{cscan: {filter: {a: {$in: [1,2]}}, dir: 1}}}}");
    assertSolutionExists(
        "{sort: {pattern: {b:1}, limit: 0, type: 'simple', node: {fetch: "
        "{filter: null, node: {ixscan: {filter: null, "
        "pattern: {a:1}, bounds: {a: [[1,1,true,true], [2,2,true,true]]}}}}}}}");
}

TEST_F(QueryPlannerTest, IndexBoundsUnindexedSortHint) {
    addIndex(BSON("a" << 1));
    runQuerySortHint(fromjson("{$or: [{a: 1}, {a: 2}]}"), BSON("b" << 1), BSON("a" << 1));

    assertNumSolutions(1U);
    assertSolutionExists(
        "{sort: {pattern: {b:1}, limit: 0, type: 'simple', node: {fetch: "
        "{filter: null, node: {ixscan: {filter: null, "
        "pattern: {a:1}, bounds: {a: [[1,1,true,true], [2,2,true,true]]}}}}}}}");
}

TEST_F(QueryPlannerTest, CompoundIndexBoundsIntersectRanges) {
    addIndex(BSON("a" << 1 << "b" << 1 << "c" << 1));
    addIndex(BSON("a" << 1 << "c" << 1));
    runQuery(fromjson("{a: {$gt: 1, $lt: 10}, c: {$gt: 1, $lt: 10}}"));

    assertNumSolutions(3U);
    assertSolutionExists("{cscan: {dir: 1}}");
    assertSolutionExists(
        "{fetch: {filter: null, node: {ixscan: {pattern: {a:1,b:1,c:1}, "
        "bounds: {a: [[1,10,false,false]], "
        "b: [['MinKey','MaxKey',true,true]], "
        "c: [[1,10,false,false]]}}}}}");
    assertSolutionExists(
        "{fetch: {filter: null, node: {ixscan: {pattern: {a:1,c:1}, "
        "bounds: {a: [[1,10,false,false]], "
        "c: [[1,10,false,false]]}}}}}");
}

// Test that planner properly unionizes the index bounds for two negation
// predicates (SERVER-13890).
TEST_F(QueryPlannerTest, IndexBoundsOrOfNegations) {
    addIndex(BSON("a" << 1));
    runQuery(fromjson("{$or: [{a: {$ne: null}}, {a: {$ne: 4}}]}"));

    assertNumSolutions(2U);
    assertSolutionExists("{cscan: {dir: 1}}");
    assertSolutionExists(
        "{fetch: {filter: null, node: {ixscan: {pattern: {a:1}, "
        "bounds: {a: [['MinKey','MaxKey',true,true]]}}}}}");
}

TEST_F(QueryPlannerTest, BoundsTypeMinKeyMaxKey) {
    params.mainCollectionInfo.options = QueryPlannerParams::NO_TABLE_SCAN;
    addIndex(BSON("a" << 1));

    runQuery(fromjson("{a: {$type: -1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{fetch: {node: {ixscan: {pattern: {a: 1}, bounds:"
        "{a: [['MinKey','MinKey',true,true]]}}}}}");

    runQuery(fromjson("{a: {$type: 127}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{fetch: {node: {ixscan: {pattern: {a: 1}, bounds:"
        "{a: [['MaxKey','MaxKey',true,true]]}}}}}");
}

//
// Tests related to building index bounds for multikey
// indices, combined with compound and $elemMatch
//

// SERVER-12475: make sure that we compound bounds, even
// for a multikey index.
TEST_F(QueryPlannerTest, CompoundMultikeyBounds) {
    // true means multikey
    addIndex(BSON("a" << 1 << "b" << 1), true);
    runQuery(fromjson("{a: 1, b: 3}"));

    assertNumSolutions(2U);
    assertSolutionExists("{cscan: {filter: {$and:[{a:1},{b:3}]}, dir: 1}}");
    assertSolutionExists(
        "{fetch: {filter: null, node: {ixscan: {filter: null, "
        "pattern: {a:1,b:1}, bounds: "
        "{a: [[1,1,true,true]], b: [[3,3,true,true]]}}}}}");
}

// Make sure that we compound bounds but do not intersect bounds
// for a compound multikey index.
TEST_F(QueryPlannerTest, CompoundMultikeyBoundsNoIntersect) {
    // true means multikey
    addIndex(BSON("a" << 1 << "b" << 1), true);
    runQuery(fromjson("{a: 1, b: {$gt: 3, $lte: 5}}"));

    assertNumSolutions(2U);
    assertSolutionExists("{cscan: {dir: 1}}");
    assertSolutionExists(
        "{fetch: {filter: {b:{$gt:3}}, node: {ixscan: {filter: null, "
        "pattern: {a:1,b:1}, bounds: "
        "{a: [[1,1,true,true]], b: [[-Infinity,5,true,true]]}}}}}");
}

//
// QueryPlannerParams option tests
//

TEST_F(QueryPlannerTest, NoTableScanBasic) {
    params.mainCollectionInfo.options = QueryPlannerParams::NO_TABLE_SCAN;
    runInvalidQuery(BSONObj());
    assertNoSolutions();

    addIndex(BSON("x" << 1));
    runInvalidQuery(BSONObj());
    assertNoSolutions();

    runQuery(fromjson("{x: {$gte: 0}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{fetch: {filter: null, node: {ixscan: "
        "{filter: null, pattern: {x: 1}}}}}");
}

TEST_F(QueryPlannerTest, NoTableScanOrWithAndChild) {
    params.mainCollectionInfo.options = QueryPlannerParams::NO_TABLE_SCAN;
    addIndex(BSON("a" << 1));
    runQuery(fromjson("{$or: [{a: 20}, {$and: [{a:1}, {b:7}]}]}"));

    ASSERT_EQUALS(getNumSolutions(), 1U);
    assertSolutionExists(
        "{fetch: {filter: null, node: {or: {nodes: ["
        "{ixscan: {filter: null, pattern: {a: 1}}}, "
        "{fetch: {filter: {b: 7}, node: {ixscan: "
        "{filter: null, pattern: {a: 1}}}}}]}}}}");
}

//
// Index Intersection.
//
// We don't exhaustively check all plans here.  Instead we check that there exists an
// intersection plan.  The blending of >1 index plans and ==1 index plans is under development
// but we want to make sure that we create an >1 index plan when we should.
//

TEST_F(QueryPlannerTest, IntersectBasicTwoPred) {
    params.mainCollectionInfo.options =
        QueryPlannerParams::NO_TABLE_SCAN | QueryPlannerParams::INDEX_INTERSECTION;
    addIndex(BSON("a" << 1));
    addIndex(BSON("b" << 1));
    runQuery(fromjson("{a:1, b:{$gt: 1}}"));

    assertSolutionExists(
        "{fetch: {filter: {a: 1, b: {$gt: 1}}, node: {andHash: {nodes: ["
        "{ixscan: {filter: null, pattern: {a:1}}},"
        "{ixscan: {filter: null, pattern: {b:1}}}]}}}}");
}

TEST_F(QueryPlannerTest, IntersectBasicTwoPredCompound) {
    params.mainCollectionInfo.options =
        QueryPlannerParams::NO_TABLE_SCAN | QueryPlannerParams::INDEX_INTERSECTION;
    addIndex(BSON("a" << 1 << "c" << 1));
    addIndex(BSON("b" << 1));
    runQuery(fromjson("{a:1, b:1, c:1}"));

    // There's an andSorted not andHash because the two seeks are point intervals.
    assertSolutionExists(
        "{fetch: {filter: {a: 1, b: 1, c: 1}, node: {andSorted: {nodes: ["
        "{ixscan: {filter: null, pattern: {a:1, c:1}}},"
        "{ixscan: {filter: null, pattern: {b:1}}}]}}}}");
}

// SERVER-12196
TEST_F(QueryPlannerTest, IntersectBasicTwoPredCompoundMatchesIdxOrder1) {
    params.mainCollectionInfo.options =
        QueryPlannerParams::NO_TABLE_SCAN | QueryPlannerParams::INDEX_INTERSECTION;
    addIndex(BSON("a" << 1));
    addIndex(BSON("b" << 1));
    runQuery(fromjson("{a:1, b:1}"));

    assertNumSolutions(3U);

    assertSolutionExists(
        "{fetch: {filter: {b:1}, node: "
        "{ixscan: {filter: null, pattern: {a:1}}}}}");
    assertSolutionExists(
        "{fetch: {filter: {a:1}, node: "
        "{ixscan: {filter: null, pattern: {b:1}}}}}");
    assertSolutionExists(
        "{fetch: {filter: {a: 1, b: 1}, node: {andSorted: {nodes: ["
        "{ixscan: {filter: null, pattern: {a:1}}},"
        "{ixscan: {filter: null, pattern: {b:1}}}]}}}}");
}

// SERVER-12196
TEST_F(QueryPlannerTest, IntersectBasicTwoPredCompoundMatchesIdxOrder2) {
    params.mainCollectionInfo.options =
        QueryPlannerParams::NO_TABLE_SCAN | QueryPlannerParams::INDEX_INTERSECTION;
    addIndex(BSON("b" << 1));
    addIndex(BSON("a" << 1));
    runQuery(fromjson("{a:1, b:1}"));

    assertNumSolutions(3U);

    assertSolutionExists(
        "{fetch: {filter: {b:1}, node: "
        "{ixscan: {filter: null, pattern: {a:1}}}}}");
    assertSolutionExists(
        "{fetch: {filter: {a:1}, node: "
        "{ixscan: {filter: null, pattern: {b:1}}}}}");
    assertSolutionExists(
        "{fetch: {filter: {a: 1, b: 1}, node: {andSorted: {nodes: ["
        "{ixscan: {filter: null, pattern: {a:1}}},"
        "{ixscan: {filter: null, pattern: {b:1}}}]}}}}");
}

TEST_F(QueryPlannerTest, IntersectManySelfIntersections) {
    params.mainCollectionInfo.options =
        QueryPlannerParams::NO_TABLE_SCAN | QueryPlannerParams::INDEX_INTERSECTION;
    addIndex(BSON("a" << 1), /*multikey=*/true);

    // This one goes to 11.
    runQuery(fromjson("{a:1, a:2, a:3, a:4, a:5, a:6, a:7, a:8, a:9, a:10, a:11}"));

    // But this one only goes to 10.
    assertSolutionExists(
        "{fetch: {node: {andSorted: {nodes: ["
        "{ixscan: {filter: null, pattern: {a:1}}},"        // 1
        "{ixscan: {filter: null, pattern: {a:1}}},"        // 2
        "{ixscan: {filter: null, pattern: {a:1}}},"        // 3
        "{ixscan: {filter: null, pattern: {a:1}}},"        // 4
        "{ixscan: {filter: null, pattern: {a:1}}},"        // 5
        "{ixscan: {filter: null, pattern: {a:1}}},"        // 6
        "{ixscan: {filter: null, pattern: {a:1}}},"        // 7
        "{ixscan: {filter: null, pattern: {a:1}}},"        // 8
        "{ixscan: {filter: null, pattern: {a:1}}},"        // 9
        "{ixscan: {filter: null, pattern: {a:1}}}]}}}}");  // 10
}

// A query with exactly kMaxSelfIntersections (10) predicates over a multikey index gets the full
// self-intersection plan without truncation.
TEST_F(QueryPlannerTest, IntersectSelfIntersectionsAtCapBoundary) {
    params.mainCollectionInfo.options =
        QueryPlannerParams::NO_TABLE_SCAN | QueryPlannerParams::INDEX_INTERSECTION;
    addIndex(BSON("a" << 1), /*multikey=*/true);

    runQuery(fromjson("{a:1, a:2, a:3, a:4, a:5, a:6, a:7, a:8, a:9, a:10}"));

    assertSolutionExists(
        "{fetch: {node: {andSorted: {nodes: ["
        "{ixscan: {filter: null, pattern: {a:1}}},"        // 1
        "{ixscan: {filter: null, pattern: {a:1}}},"        // 2
        "{ixscan: {filter: null, pattern: {a:1}}},"        // 3
        "{ixscan: {filter: null, pattern: {a:1}}},"        // 4
        "{ixscan: {filter: null, pattern: {a:1}}},"        // 5
        "{ixscan: {filter: null, pattern: {a:1}}},"        // 6
        "{ixscan: {filter: null, pattern: {a:1}}},"        // 7
        "{ixscan: {filter: null, pattern: {a:1}}},"        // 8
        "{ixscan: {filter: null, pattern: {a:1}}},"        // 9
        "{ixscan: {filter: null, pattern: {a:1}}}]}}}}");  // 10
}

// internalQueryEnumerationMaxIntersectPerAnd bounds how many intersection choices the enumerator
// generates per AND node; single-index plans are unaffected.
TEST_F(QueryPlannerTest, IntersectPerAndLimitCapsIntersectionChoices) {
    QueryKnobGuardForTest maxIntersectPerAnd{
        opCtx.get(), "internalQueryEnumerationMaxIntersectPerAnd", 1};
    params.mainCollectionInfo.options =
        QueryPlannerParams::NO_TABLE_SCAN | QueryPlannerParams::INDEX_INTERSECTION;
    addIndex(BSON("a" << 1));
    addIndex(BSON("b" << 1));
    addIndex(BSON("c" << 1));

    runQuery(fromjson("{a: 1, b: 1, c: 1}"));

    // Three intersection pairs are possible ({a,b}, {a,c}, {b,c}), but the limit stops enumeration
    // after it is exceeded, so we get the three single-index plans plus a truncated set of
    // intersection plans.
    assertSolutionExists(
        "{fetch: {filter: {b:1,c:1}, node: {ixscan: {filter: null, pattern: {a:1}}}}}");
    assertSolutionExists(
        "{fetch: {filter: {a:1,c:1}, node: {ixscan: {filter: null, pattern: {b:1}}}}}");
    assertSolutionExists(
        "{fetch: {filter: {a:1,b:1}, node: {ixscan: {filter: null, pattern: {c:1}}}}}");
    assertSolutionExists(
        "{fetch: {filter: {a:1,b:1,c:1}, node: {andSorted: {nodes: ["
        "{ixscan: {filter: null, pattern: {a:1}}},"
        "{ixscan: {filter: null, pattern: {b:1}}}]}}}}");
    // With the default limit (3) this query produces all three intersection pairs (6 solutions
    // total); the limit of 1 must have truncated that set.
    ASSERT_LT(getNumSolutions(), 6U);
    for (const auto& soln : solns) {
        ASSERT_TRUE(soln->_enumeratorExplainInfo.hitIndexedAndLimit)
            << "solution did not report hitIndexedAndLimit: " << soln->toString();
    }
}

TEST_F(QueryPlannerTest, CannotIntersectSubnodes) {
    params.mainCollectionInfo.options =
        QueryPlannerParams::NO_TABLE_SCAN | QueryPlannerParams::INDEX_INTERSECTION;
    addIndex(BSON("a" << 1));
    addIndex(BSON("b" << 1));
    addIndex(BSON("c" << 1));
    addIndex(BSON("d" << 1));

    runQuery(fromjson("{$or: [{a: 1}, {b: 1}], $or: [{c: 1}, {d: 1}]}"));

    assertNumSolutions(2U);
    assertSolutionExists(
        "{fetch: {filter: {$or: [{c: 1}, {d: 1}]}, node: {or: {nodes: ["
        "{ixscan: {filter: null, pattern: {a: 1}}},"
        "{ixscan: {filter: null, pattern: {b: 1}}}"
        "]}}}}");
    assertSolutionExists(
        "{fetch: {filter: {$or: [{a: 1}, {b: 1}]}, node: {or: {nodes: ["
        "{ixscan: {filter: null, pattern: {c: 1}}},"
        "{ixscan: {filter: null, pattern: {d: 1}}}"
        "]}}}}");
}

TEST_F(QueryPlannerTest, IntersectSubtreeAndPred) {
    params.mainCollectionInfo.options =
        QueryPlannerParams::NO_TABLE_SCAN | QueryPlannerParams::INDEX_INTERSECTION;
    addIndex(BSON("a" << 1));
    addIndex(BSON("b" << 1));
    addIndex(BSON("c" << 1));
    runQuery(fromjson("{a: 1, $or: [{b:1}, {c:1}]}"));

    // This (can be) rewritten to $or:[ {a:1, b:1}, {c:1, d:1}].  We don't look for the various
    // single $or solutions as that's tested elsewhere.  We look for the intersect solution,
    // where each AND inside of the root OR is an and_sorted.
    size_t matches = 0;
    matches += numSolutionMatches(
        "{fetch: {filter: {a:1,$or:[{b:1},{c:1}]}, node: {or: {nodes: ["
        "{andSorted: {nodes: ["
        "{ixscan: {filter: null, pattern: {'a':1}}},"
        "{ixscan: {filter: null, pattern: {'b':1}}}]}},"
        "{andSorted: {nodes: ["
        "{ixscan: {filter: null, pattern: {'a':1}}},"
        "{ixscan: {filter: null, pattern: {'c':1}}}]}}]}}}}");
    matches += numSolutionMatches(
        "{fetch: {filter: {a:1,$or:[{b:1},{c:1}]}, node: {andHash: {nodes:["
        "{or: {nodes: [{ixscan:{filter:null, pattern:{b:1}}},"
        "{ixscan:{filter:null, pattern:{c:1}}}]}},"
        "{ixscan:{filter: null, pattern:{a:1}}}]}}}}");
    ASSERT_GREATER_THAN_OR_EQUALS(matches, 1U);
}

TEST_F(QueryPlannerTest, IntersectElemMatch) {
    params.mainCollectionInfo.options =
        QueryPlannerParams::NO_TABLE_SCAN | QueryPlannerParams::INDEX_INTERSECTION;
    addIndex(BSON("a.b" << 1));
    addIndex(BSON("a.c" << 1));
    runQuery(fromjson("{a : {$elemMatch: {b:1, c:1}}}"));
    assertSolutionExists(
        "{fetch: {filter: {a:{$elemMatch:{b:1, c:1}}},"
        "node: {andSorted: {nodes: ["
        "{ixscan: {filter: null, pattern: {'a.b':1}}},"
        "{ixscan: {filter: null, pattern: {'a.c':1}}}]}}}}");
}

TEST_F(QueryPlannerTest, IntersectSortFromAndHash) {
    params.mainCollectionInfo.options =
        QueryPlannerParams::NO_TABLE_SCAN | QueryPlannerParams::INDEX_INTERSECTION;
    addIndex(BSON("a" << 1));
    addIndex(BSON("b" << 1));
    runQuerySortProj(fromjson("{a: 1, b:{$gt: 1}}"), fromjson("{b:1}"), BSONObj());

    // This provides the sort.
    assertSolutionExists(
        "{fetch: {filter: {a: 1, b: {$gt: 1}}, node: {andHash: {nodes: ["
        "{ixscan: {filter: null, pattern: {a:1}}},"
        "{ixscan: {filter: null, pattern: {b:1}}}]}}}}");

    // Rearrange the preds, shouldn't matter.
    runQuerySortProj(fromjson("{b: 1, a:{$lt: 7}}"), fromjson("{b:1}"), BSONObj());
    assertSolutionExists(
        "{fetch: {filter: {b: 1, a: {$lt: 7}}, node: {andHash: {nodes: ["
        "{ixscan: {filter: null, pattern: {a:1}}},"
        "{ixscan: {filter: null, pattern: {b:1}}}]}}}}");
}

TEST_F(QueryPlannerTest, IntersectCanBeVeryBig) {
    params.mainCollectionInfo.options =
        QueryPlannerParams::NO_TABLE_SCAN | QueryPlannerParams::INDEX_INTERSECTION;
    addIndex(BSON("a" << 1));
    addIndex(BSON("b" << 1));
    addIndex(BSON("c" << 1));
    addIndex(BSON("d" << 1));
    runQuery(
        fromjson("{$or: [{ 'a' : null, 'b' : 94, 'c' : null, 'd' : null },"
                 "{ 'a' : null, 'b' : 98, 'c' : null, 'd' : null },"
                 "{ 'a' : null, 'b' : 1, 'c' : null, 'd' : null },"
                 "{ 'a' : null, 'b' : 2, 'c' : null, 'd' : null },"
                 "{ 'a' : null, 'b' : 7, 'c' : null, 'd' : null },"
                 "{ 'a' : null, 'b' : 9, 'c' : null, 'd' : null },"
                 "{ 'a' : null, 'b' : 16, 'c' : null, 'd' : null }]}"));

    assertNumSolutions(internalQueryEnumerationMaxOrSolutions.load());
}

// Ensure that disabling AND_SORTED intersection works properly.
TEST_F(QueryPlannerTest, IntersectDisabledAndSort) {
    // Disable sort-based intersection.
    unittest::ServerParameterGuard disableSortIntersection(
        "internalQueryPlannerEnableSortIndexIntersection", false);
    params.mainCollectionInfo.options =
        QueryPlannerParams::NO_TABLE_SCAN | QueryPlannerParams::INDEX_INTERSECTION;

    addIndex(BSON("a" << 1));
    addIndex(BSON("b" << 1));
    runQuery(fromjson("{a:1, b:1}"));

    assertNumSolutions(3U);

    assertSolutionExists(
        "{fetch: {filter: {b:1}, node: "
        "{ixscan: {filter: null, pattern: {a:1}}}}}");
    assertSolutionExists(
        "{fetch: {filter: {a:1}, node: "
        "{ixscan: {filter: null, pattern: {b:1}}}}}");
    assertSolutionExists(
        "{fetch: {filter: {a: 1, b: 1}, node: {andHash: {nodes: ["
        "{ixscan: {filter: null, pattern: {a:1}}},"
        "{ixscan: {filter: null, pattern: {b:1}}}]}}}}");
}

// Ensure that disabling AND_HASH intersection works properly.
TEST_F(QueryPlannerTest, IntersectDisableAndHash) {
    // Turn index intersection on but disable hash-based intersection.
    QueryKnobGuardForTest disableHashIntersection{
        opCtx.get(), "internalQueryPlannerEnableHashIntersection", false};
    params.mainCollectionInfo.options =
        QueryPlannerParams::NO_TABLE_SCAN | QueryPlannerParams::INDEX_INTERSECTION;

    addIndex(BSON("a" << 1));
    addIndex(BSON("b" << 1));
    addIndex(BSON("c" << 1));

    runQuery(fromjson("{a: {$gt: 1}, b: 1, c: 1}"));

    // We should do an AND_SORT intersection of {b: 1} and {c: 1}, but no AND_HASH plans.
    assertNumSolutions(4U);
    assertSolutionExists(
        "{fetch: {filter: {b: 1, c: 1}, node: {ixscan: "
        "{pattern: {a: 1}, bounds: {a: [[1,Infinity,false,true]]}}}}}");
    assertSolutionExists(
        "{fetch: {filter: {a:{$gt:1},c:1}, node: {ixscan: "
        "{pattern: {b: 1}, bounds: {b: [[1,1,true,true]]}}}}}");
    assertSolutionExists(
        "{fetch: {filter: {a:{$gt:1},b:1}, node: {ixscan: "
        "{pattern: {c: 1}, bounds: {c: [[1,1,true,true]]}}}}}");
    assertSolutionExists(
        "{fetch: {filter: {a:{$gt:1}, b: 1, c: 1}, node: {andSorted: {nodes: ["
        "{ixscan: {filter: null, pattern: {b:1}}},"
        "{ixscan: {filter: null, pattern: {c:1}}}]}}}}");
}

// Ensure that disabling AND_SORTED and AND_HASHED intersection works properly.
TEST_F(QueryPlannerTest, IntersectDisabledAndSortAndHash) {
    // Disable sort and hash based intersection.
    unittest::ServerParameterGuard disableSortIntersection(
        "internalQueryPlannerEnableSortIndexIntersection", false);
    unittest::ServerParameterGuard disableHashedIntersection(
        "internalQueryPlannerEnableHashIntersection", false);
    params.mainCollectionInfo.options =
        QueryPlannerParams::NO_TABLE_SCAN | QueryPlannerParams::INDEX_INTERSECTION;

    addIndex(BSON("a" << 1));
    addIndex(BSON("b" << 1));
    runQuery(fromjson("{a:1, b:1}"));

    assertNumSolutions(2U);
    // There should be no AND_HASH or AND_SORTED plans.
    assertSolutionExists(
        "{fetch: {filter: {b:1}, node: "
        "{ixscan: {filter: null, pattern: {a:1}}}}}");
    assertSolutionExists(
        "{fetch: {filter: {a:1}, node: "
        "{ixscan: {filter: null, pattern: {b:1}}}}}");
}

//
// Index intersection cases for SERVER-12825: make sure that
// we don't generate an ixisect plan if a compound index is
// available instead.
//

// SERVER-12825
TEST_F(QueryPlannerTest, IntersectCompoundInsteadBasic) {
    params.mainCollectionInfo.options =
        QueryPlannerParams::NO_TABLE_SCAN | QueryPlannerParams::INDEX_INTERSECTION;
    addIndex(BSON("a" << 1));
    addIndex(BSON("b" << 1));
    addIndex(BSON("a" << 1 << "b" << 1));
    runQuery(fromjson("{a: 1, b: 1}"));

    assertNumSolutions(3U);
    assertSolutionExists(
        "{fetch: {filter: {b:1}, node: "
        "{ixscan: {filter: null, pattern: {a:1}}}}}");
    assertSolutionExists(
        "{fetch: {filter: {a:1}, node: "
        "{ixscan: {filter: null, pattern: {b:1}}}}}");
    assertSolutionExists(
        "{fetch: {filter: null, node: "
        "{ixscan: {filter: null, pattern: {a:1,b:1}}}}}");
}

// SERVER-12825
TEST_F(QueryPlannerTest, IntersectCompoundInsteadThreeCompoundIndices) {
    params.mainCollectionInfo.options =
        QueryPlannerParams::NO_TABLE_SCAN | QueryPlannerParams::INDEX_INTERSECTION;
    addIndex(BSON("a" << 1 << "b" << 1));
    addIndex(BSON("c" << 1 << "d" << 1));
    addIndex(BSON("a" << 1 << "c" << -1 << "b" << -1 << "d" << 1));
    runQuery(fromjson("{a: 1, b: 1, c: 1, d: 1}"));

    assertNumSolutions(3U);
    assertSolutionExists(
        "{fetch: {filter: {$and: [{c:1},{d:1}]}, node: "
        "{ixscan: {filter: null, pattern: {a:1,b:1}}}}}");
    assertSolutionExists(
        "{fetch: {filter: {$and:[{a:1},{b:1}]}, node: "
        "{ixscan: {filter: null, pattern: {c:1,d:1}}}}}");
    assertSolutionExists(
        "{fetch: {filter: null, node: "
        "{ixscan: {filter: null, pattern: {a:1,c:-1,b:-1,d:1}}}}}");
}

// SERVER-12825
TEST_F(QueryPlannerTest, IntersectCompoundInsteadUnusedField) {
    params.mainCollectionInfo.options =
        QueryPlannerParams::NO_TABLE_SCAN | QueryPlannerParams::INDEX_INTERSECTION;
    addIndex(BSON("a" << 1));
    addIndex(BSON("b" << 1));
    addIndex(BSON("a" << 1 << "b" << 1 << "c" << 1));
    runQuery(fromjson("{a: 1, b: 1}"));

    assertNumSolutions(3U);
    assertSolutionExists(
        "{fetch: {filter: {b:1}, node: "
        "{ixscan: {filter: null, pattern: {a:1}}}}}");
    assertSolutionExists(
        "{fetch: {filter: {a:1}, node: "
        "{ixscan: {filter: null, pattern: {b:1}}}}}");
    assertSolutionExists(
        "{fetch: {filter: null, node: "
        "{ixscan: {filter: null, pattern: {a:1,b:1,c:1}}}}}");
}

// SERVER-12825
TEST_F(QueryPlannerTest, IntersectCompoundInsteadUnusedField2) {
    params.mainCollectionInfo.options =
        QueryPlannerParams::NO_TABLE_SCAN | QueryPlannerParams::INDEX_INTERSECTION;
    addIndex(BSON("a" << 1 << "b" << 1));
    addIndex(BSON("c" << 1 << "d" << 1));
    addIndex(BSON("a" << 1 << "b" << 1 << "c" << 1));
    runQuery(fromjson("{a: 1, c: 1}"));

    assertNumSolutions(3U);
    assertSolutionExists(
        "{fetch: {filter: {c:1}, node: "
        "{ixscan: {filter: null, pattern: {a:1,b:1}}}}}");
    assertSolutionExists(
        "{fetch: {filter: {a:1}, node: "
        "{ixscan: {filter: null, pattern: {c:1,d:1}}}}}");
    assertSolutionExists(
        "{fetch: {filter: null, node: "
        "{ixscan: {filter: null, pattern: {a:1,b:1,c:1}}}}}");
}

// Make sure a top-level $or hits the limiting number
// of solutions that we are willing to consider.
TEST_F(QueryPlannerTest, OrEnumerationLimit) {
    params.mainCollectionInfo.options = QueryPlannerParams::NO_TABLE_SCAN;
    addIndex(BSON("a" << 1));
    addIndex(BSON("b" << 1));

    // 6 $or clauses, each with 2 indexed predicates
    // means 2^6 = 64 possibilities. We should hit the limit.
    runQuery(
        fromjson("{$or: [{a: 1, b: 1},"
                 "{a: 2, b: 2},"
                 "{a: 3, b: 3},"
                 "{a: 4, b: 4},"
                 "{a: 5, b: 5},"
                 "{a: 6, b: 6}]}"));

    assertNumSolutions(internalQueryEnumerationMaxOrSolutions.load());
}

TEST_F(QueryPlannerTest, OrEnumerationLimit2) {
    params.mainCollectionInfo.options = QueryPlannerParams::NO_TABLE_SCAN;
    addIndex(BSON("a" << 1));
    addIndex(BSON("b" << 1));
    addIndex(BSON("c" << 1));
    addIndex(BSON("d" << 1));

    // 3 $or clauses, and a few other preds. Each $or clause can
    // generate up to the max number of allowed $or enumerations.
    runQuery(
        fromjson("{$or: [{a: 1, b: 1, c: 1, d: 1},"
                 "{a: 2, b: 2, c: 2, d: 2},"
                 "{a: 3, b: 3, c: 3, d: 3}]}"));

    assertNumSolutions(internalQueryEnumerationMaxOrSolutions.load());
}

// SERVER-13104: test that we properly enumerate all solutions for nested $or.
TEST_F(QueryPlannerTest, EnumerateNestedOr) {
    params.mainCollectionInfo.options = QueryPlannerParams::NO_TABLE_SCAN;
    addIndex(BSON("a" << 1));
    addIndex(BSON("b" << 1));
    addIndex(BSON("c" << 1));

    runQuery(fromjson("{d: 1, $or: [{a: 1, b: 1}, {c: 1}]}"));

    assertNumSolutions(2U);
    assertSolutionExists(
        "{fetch: {filter: {d: 1}, node: {or: {nodes: ["
        "{fetch: {filter: {b: 1}, node: {ixscan: {pattern: {a: 1}}}}},"
        "{ixscan: {pattern: {c: 1}}}]}}}}");
    assertSolutionExists(
        "{fetch: {filter: {d: 1}, node: {or: {nodes: ["
        "{fetch: {filter: {a: 1}, node: {ixscan: {pattern: {b: 1}}}}},"
        "{ixscan: {pattern: {c: 1}}}]}}}}");
}

// SERVER-13104: test that we properly enumerate all solutions for nested $or.
TEST_F(QueryPlannerTest, EnumerateNestedOr2) {
    params.mainCollectionInfo.options = QueryPlannerParams::NO_TABLE_SCAN;
    addIndex(BSON("a" << 1));
    addIndex(BSON("b" << 1));
    addIndex(BSON("c" << 1));
    addIndex(BSON("d" << 1));
    addIndex(BSON("e" << 1));
    addIndex(BSON("f" << 1));

    runQuery(fromjson("{a: 1, b: 1, $or: [{c: 1, d: 1}, {e: 1, f: 1}]}"));

    assertNumSolutions(6U);

    // Four possibilities from indexing the $or.
    assertSolutionExists(
        "{fetch: {filter: {a: 1, b: 1}, node: {or: {nodes: ["
        "{fetch: {filter: {d: 1}, node: {ixscan: {pattern: {c: 1}}}}},"
        "{fetch: {filter: {f: 1}, node: {ixscan: {pattern: {e: 1}}}}}"
        "]}}}}");
    assertSolutionExists(
        "{fetch: {filter: {a: 1, b: 1}, node: {or: {nodes: ["
        "{fetch: {filter: {c: 1}, node: {ixscan: {pattern: {d: 1}}}}},"
        "{fetch: {filter: {f: 1}, node: {ixscan: {pattern: {e: 1}}}}}"
        "]}}}}");
    assertSolutionExists(
        "{fetch: {filter: {a: 1, b: 1}, node: {or: {nodes: ["
        "{fetch: {filter: {d: 1}, node: {ixscan: {pattern: {c: 1}}}}},"
        "{fetch: {filter: {e: 1}, node: {ixscan: {pattern: {f: 1}}}}}"
        "]}}}}");
    assertSolutionExists(
        "{fetch: {filter: {a: 1, b: 1}, node: {or: {nodes: ["
        "{fetch: {filter: {c: 1}, node: {ixscan: {pattern: {d: 1}}}}},"
        "{fetch: {filter: {e: 1}, node: {ixscan: {pattern: {f: 1}}}}}"
        "]}}}}");

    // Two possibilties from outside the $or.
    assertSolutionExists("{fetch: {node: {ixscan: {pattern: {a: 1}}}}}");
    assertSolutionExists("{fetch: {node: {ixscan: {pattern: {b: 1}}}}}");
}


TEST_F(QueryPlannerTest, FloatingPointInKeyPattern) {
    params.mainCollectionInfo.options = QueryPlannerParams::NO_TABLE_SCAN;

    addIndex(BSON("a" << -0.1));

    runQuerySortProj(fromjson("{a: {$gte: 3, $lte: 5}}"), fromjson("{a: 1}"), BSONObj());

    assertNumSolutions(1U);
    assertSolutionExists(
        "{fetch: {filter: null, node: {ixscan: {pattern: {a: -0.1}, "
        "bounds: {a: [[3, 5, true, true]]}}}}}");
}

TEST_F(QueryPlannerTest, KeyPatternOverflowsInt) {
    params.mainCollectionInfo.options = QueryPlannerParams::NO_TABLE_SCAN;

    addIndex(BSON("a" << -2147483649LL));

    runQuerySortProj(fromjson("{a: {$gte: 3, $lte: 5}}"), fromjson("{a: 1}"), BSONObj());

    assertNumSolutions(1U);
    assertSolutionExists(
        "{fetch: {filter: null, node: {ixscan: {pattern: {a: -2147483649}, "
        "bounds: {a: [[3, 5, true, true]]}}}}}");
}


TEST_F(QueryPlannerTest, NorWithSingleChildCanUseIndexAfterComplementingBounds) {
    params.mainCollectionInfo.options = QueryPlannerParams::NO_TABLE_SCAN;

    addIndex(BSON("a" << 1));
    runQuery(fromjson("{$nor: [{a: {$lt: 3}}]}"));

    assertNumSolutions(1U);
    assertSolutionExists(
        "{fetch: {filter: null, node: {ixscan: {pattern: {a: 1}, bounds:"
        "{a: [['MinKey', -Infinity, true, false], [3, 'MaxKey', true, true]]}}}}}");
}

// Multiple indexes
TEST_F(QueryPlannerTest, PlansForMultipleIndexesOnTheSameKeyPatternAreGenerated) {
    CollatorInterfaceMock reverseCollator(CollatorInterfaceMock::MockType::kReverseString);
    CollatorInterfaceMock equalCollator(CollatorInterfaceMock::MockType::kAlwaysEqual);
    addIndex(BSON("a" << 1), &reverseCollator, "reverse"sv);
    addIndex(BSON("a" << 1), &equalCollator, "forward"sv);

    runQuery(BSON("a" << 1));

    assertNumSolutions(3U);
    assertSolutionExists("{fetch: {node: {ixscan: {name: 'reverse'}}}}");
    assertSolutionExists("{fetch: {node: {ixscan: {name: 'forward'}}}}");
    assertSolutionExists("{cscan: {dir: 1}}");
}


TEST_F(QueryPlannerTest, EmptyQueryWithoutProjectionUsesCollscan) {
    addIndex(BSON("a" << 1));
    runQuery(BSONObj());
    assertNumSolutions(1);
    assertSolutionExists("{cscan: {dir: 1}}");
}

TEST_F(QueryPlannerTest, EmptyQueryForCountUsesCountScanOnIdIndex) {
    // An unfiltered aggregation $count reaches the planner as a count-like query with an empty
    // predicate. Even in the presence of inapplicable secondary indexes, the planner should
    // enumerate a COUNT_SCAN of the _id index instead of only a collection scan.
    addIndex(BSON("a" << 1));
    setIsCountLike();
    runQuery(BSONObj());
    assertNumSolutions(1);
    assertSolutionExists(
        "{count_scan: {pattern: {_id: 1}, startKey: [{'$minKey': 1}], endKey: [{'$maxKey': 1}], "
        "startKeyInclusive: true, endKeyInclusive: true}}");
}

TEST_F(QueryPlannerTest, EmptyQueryForCountFallsBackToCollscanWhenKnobDisabled) {
    addIndex(BSON("a" << 1));
    setIsCountLike();
    QueryKnobGuardForTest knobGuard(
        opCtx.get(),
        std::string_view{"internalQueryPlannerEnableCountScanForUnfilteredCount"},
        false);
    runQuery(BSONObj());
    assertNumSolutions(1);
    assertSolutionExists("{cscan: {dir: 1}}");
}

TEST_F(QueryPlannerTest, EmptyQueryForCountFallsBackToCollscanWithShardFilter) {
    // Shard filtering requires the documents themselves, so the planner should fall back to a
    // collection scan in that case.
    addIndex(BSON("a" << 1));
    setIsCountLike();
    params.mainCollectionInfo.options |= QueryPlannerParams::INCLUDE_SHARD_FILTER;
    runQuery(BSONObj());
    assertNumSolutions(1);
    assertSolutionExists("{sharding_filter: {node: {cscan: {dir: 1}}}}");
}

TEST_F(QueryPlannerTest, EmptyQueryForCountPlansWholeIndexScanWithSkipAndLimit) {
    // The planner wraps the solutions in LIMIT/SKIP stages for the count command's skip and
    // limit; the enforcing CountStage is added above the plan root in getExecutorCount(). The
    // LIMIT root prevents turnIxscanIntoCount() from converting the whole index scan into a
    // COUNT_SCAN, so the fallback solution is a whole index scan over the _id index.
    addIndex(BSON("a" << 1));
    setIsCountLike();
    runQuerySkipLimit(BSONObj(), 5, 10);
    assertNumSolutions(2);
    assertSolutionExists(
        "{limit: {n: 10, node: {skip: {n: 5, node: {ixscan: {pattern: {_id: 1}, "
        "bounds: {_id: [['MinKey', 'MaxKey', true, true]]}}}}}}}");
    assertSolutionExists("{limit: {n: 10, node: {skip: {n: 5, node: {cscan: {dir: 1}}}}}}");
}

TEST_F(QueryPlannerTest, EmptyQueryWithProjectionUsesCoveredIxscanIfEnabled) {
    params.mainCollectionInfo.options = QueryPlannerParams::GENERATE_COVERED_IXSCANS;
    addIndex(BSON("a" << 1));
    runQueryAsCommand(fromjson("{find: 'testns', projection: {_id: 0, a: 1}}"));
    assertNumSolutions(1);
    assertSolutionExists(
        "{proj: {spec: {_id: 0, a: 1}, node: "
        "{ixscan: {filter: null, pattern: {a: 1},"
        "bounds: {a: [['MinKey', 'MaxKey', true, true]]}}}}}");
}

TEST_F(QueryPlannerTest, EmptyQueryWithProjectionDoesNotUseCoveredIxscanIfDisabled) {
    params.mainCollectionInfo.options &= ~QueryPlannerParams::GENERATE_COVERED_IXSCANS;
    addIndex(BSON("a" << 1));
    runQueryAsCommand(fromjson("{find: 'testns', projection: {_id: 0, a: 1}}"));
    assertNumSolutions(1);
    assertSolutionExists(
        "{proj: {spec: {_id: 0, a: 1}, node: "
        "{cscan: {dir: 1}}}}");
}

TEST_F(QueryPlannerTest, EmptyQueryWithProjectionUsesCoveredIxscanOnCompoundIndexIfEnabled) {
    params.mainCollectionInfo.options = QueryPlannerParams::GENERATE_COVERED_IXSCANS;
    addIndex(BSON("a" << 1 << "b" << 1 << "c" << 1));
    runQueryAsCommand(fromjson("{find: 'testns', projection: {_id: 0, a: 1, c: 1}}"));
    assertNumSolutions(1);
    assertSolutionExists(
        "{proj: {spec: {_id: 0, a: 1, c: 1}, node: "
        "{ixscan: {filter: null, pattern: {a: 1, b: 1, c: 1}, bounds:"
        "{a: [['MinKey', 'MaxKey', true, true]], b: [['MinKey', 'MaxKey', true, true]],"
        "c: [['MinKey', 'MaxKey', true, true]]}}}}}");
}

TEST_F(QueryPlannerTest, EmptyQueryWithProjectionDoesNotUseCoveredIxscanOnCompoundIndexIfDisabled) {
    params.mainCollectionInfo.options &= ~QueryPlannerParams::GENERATE_COVERED_IXSCANS;
    addIndex(BSON("a" << 1 << "b" << 1 << "c" << 1));
    runQueryAsCommand(fromjson("{find: 'testns', projection: {_id: 0, a: 1, c: 1}}"));
    assertNumSolutions(1);
    assertSolutionExists(
        "{proj: {spec: {_id: 0, a: 1, c: 1}, node: "
        "{cscan: {dir: 1}}}}");
}

TEST_F(QueryPlannerTest, EmptyQueryWithProjectionDoesNotConsiderNonHintedIndices) {
    params.mainCollectionInfo.options = QueryPlannerParams::GENERATE_COVERED_IXSCANS;
    addIndex(BSON("a" << 1));
    runQueryAsCommand(fromjson("{find: 'testns', projection: {_id: 0, a: 1}, hint: {_id: 1}}"));
    assertNumSolutions(1);
    assertSolutionExists(
        "{proj: {spec: {_id: 0, a: 1}, node: "
        "{fetch: {filter: null, node: "
        "{ixscan: {filter: null, pattern: {_id: 1}, "
        "bounds: {_id: [['MinKey', 'MaxKey', true, true]]}}}}}}}");
}

TEST_F(QueryPlannerTest, EmptyQueryWithProjectionUsesCollscanIfNoCoveredIxscans) {
    params.mainCollectionInfo.options = QueryPlannerParams::GENERATE_COVERED_IXSCANS;
    addIndex(BSON("a" << 1));
    runQueryAsCommand(fromjson("{find: 'testns', projection: {a: 1}}"));
    assertNumSolutions(1);
    assertSolutionExists(
        "{proj: {spec: {a: 1}, node:"
        "{cscan: {dir: 1}}}}");
}

TEST_F(QueryPlannerTest,
       EmptyQueryWithProjectionUsesCoveredIxscanOnDotttedNonMultikeyIndexIfEnabled) {
    params.mainCollectionInfo.options = QueryPlannerParams::GENERATE_COVERED_IXSCANS;
    addIndex(BSON("a.b" << 1));
    runQueryAsCommand(fromjson("{find: 'testns', projection: {_id: 0, 'a.b': 1}}"));
    assertNumSolutions(1);
    assertSolutionExists(
        "{proj: {spec: {_id: 0, 'a.b': 1}, node: "
        "{ixscan: {filter: null, pattern: {'a.b': 1},"
        "bounds: {'a.b': [['MinKey', 'MaxKey', true, true]]}}}}}");
}

TEST_F(QueryPlannerTest,
       EmptyQueryWithProjectionDoesNotUseCoveredIxscanOnDotttedNonMultikeyIndexIfDisabled) {
    params.mainCollectionInfo.options &= ~QueryPlannerParams::GENERATE_COVERED_IXSCANS;
    addIndex(BSON("a.b" << 1));
    runQueryAsCommand(fromjson("{find: 'testns', projection: {_id: 0, 'a.b': 1}}"));
    assertNumSolutions(1);
    assertSolutionExists(
        "{proj: {spec: {_id: 0, 'a.b': 1}, node: "
        "{cscan: {dir: 1}}}}");
}

TEST_F(QueryPlannerTest, EmptyQueryWithProjectionUsesCollscanIfIndexIsMultikey) {
    params.mainCollectionInfo.options = QueryPlannerParams::GENERATE_COVERED_IXSCANS;
    constexpr bool isMultikey = true;
    addIndex(BSON("a" << 1 << "b" << 1), isMultikey);
    runQueryAsCommand(fromjson("{find: 'testns', projection: {_id: 0, a: 1, b: 1}}"));
    assertNumSolutions(1);
    assertSolutionExists(
        "{proj: {spec: {_id: 0, a: 1, b: 1}, node: "
        "{cscan: {dir: 1}}}}");
}

TEST_F(QueryPlannerTest, EmptyQueryWithProjectionUsesCollscanIfIndexIsSparse) {
    params.mainCollectionInfo.options = QueryPlannerParams::GENERATE_COVERED_IXSCANS;
    constexpr bool isMultikey = false;
    constexpr bool isSetSparseByUser = true;
    addIndex(BSON("a" << 1), isMultikey, isSetSparseByUser);
    runQueryAsCommand(fromjson("{find: 'testns', projection: {_id: 0, a: 1, b: 1}}"));
    assertNumSolutions(1);
    assertSolutionExists(
        "{proj: {spec: {_id: 0, a: 1, b: 1}, node: "
        "{cscan: {dir: 1}}}}");
}

TEST_F(QueryPlannerTest, EmptyQueryWithProjectionUsesCollscanIfIndexIsPartial) {
    params.mainCollectionInfo.options = QueryPlannerParams::GENERATE_COVERED_IXSCANS;
    AlwaysFalseMatchExpression matchExpr;
    addIndex(BSON("a" << 1), &matchExpr);
    runQueryAsCommand(fromjson("{find: 'testns', projection: {_id: 0, a: 1}}"));
    assertNumSolutions(1);
    assertSolutionExists(
        "{proj: {spec: {_id: 0, a: 1}, node: "
        "{cscan: {dir: 1}}}}");
}

TEST_F(QueryPlannerTest, EmptyQueryWithProjectionUsesCollscanIfIndexIsText) {
    params.mainCollectionInfo.options = QueryPlannerParams::GENERATE_COVERED_IXSCANS;
    addIndex(BSON("a" << "text"));
    runQueryAsCommand(fromjson("{find: 'testns', projection: {_id: 0, a: 1}}"));
    assertNumSolutions(1);
    assertSolutionExists(
        "{proj: {spec: {_id: 0, a: 1}, node: "
        "{cscan: {dir: 1}}}}");
}

TEST_F(QueryPlannerTest, EmptyQueryWithProjectionUsesCollscanIfIndexIsGeo) {
    params.mainCollectionInfo.options = QueryPlannerParams::GENERATE_COVERED_IXSCANS;
    addIndex(BSON("a" << "2dsphere"));
    runQueryAsCommand(fromjson("{find: 'testns', projection: {_id: 0, a: 1}}"));
    assertNumSolutions(1);
    assertSolutionExists(
        "{proj: {spec: {_id: 0, a: 1}, node: "
        "{cscan: {dir: 1}}}}");
}

TEST_F(QueryPlannerTest, EmptyQueryWithProjectionUsesCollscanIfIndexCollationDiffers) {
    params.mainCollectionInfo.options = QueryPlannerParams::GENERATE_COVERED_IXSCANS;
    CollatorInterfaceMock collator(CollatorInterfaceMock::MockType::kReverseString);
    addIndex(BSON("a" << 1), &collator);
    runQueryAsCommand(fromjson("{find: 'testns', projection: {_id: 0, a: 1}}"));
    assertNumSolutions(1);
    assertSolutionExists(
        "{proj: {spec: {_id: 0, a: 1}, node: "
        "{cscan: {dir: 1}}}}");
}


TEST_F(QueryPlannerTest, NoFetchStageWhenSingleFieldSortIsCoveredByIndex) {
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(fromjson("{a: 1, b: 1}"));

    // Sort on 'b'.
    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {a: {$gt: 0}}, projection: {a: 1, b:1, _id: 0}, "
                 "sort: {b: 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{sort: {pattern: {b: 1}, limit: 0, type: 'default', node:"
        "{proj: {spec: {a: 1, b: 1, _id: 0}, node:"
        "{ixscan: {pattern: {a: 1, b: 1}}}}}}}");
    ASSERT_TRUE(static_cast<const SortNode*>(solns.front()->root())->sortIsCovered);
}

TEST_F(QueryPlannerTest, NoFetchStageWhenTwoFieldAscendingSortIsCoveredByIndex) {
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(fromjson("{a: 1, b: 1}"));

    // Sort on 'b', 'a'.
    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {a: {$gt: 0}}, projection: {a: 1, b:1, _id: 0}, "
                 "sort: {b: 1, a: 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{sort: {pattern: {b: 1, a: 1}, limit: 0, type: 'default', node:"
        "{proj: {spec: {a: 1, b: 1, _id: 0}, node:"
        "{ixscan: {pattern: {a: 1, b: 1}}}}}}}");
}

TEST_F(QueryPlannerTest, NoFetchStageWhenTwoFieldMixedSortOrderSortIsCoveredByIndex) {
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(fromjson("{a: 1, b: 1}"));

    // Sort on 'b', 'a' descending.
    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {a: {$gt: 0}}, projection: {a: 1, b:1, _id: 0}, "
                 "sort: {b: 1, a: -1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{sort: {pattern: {b: 1, a: -1}, limit: 0, type: 'default', node:"
        "{proj: {spec: {a: 1, b: 1, _id: 0}, node: {ixscan: {pattern: {a: 1, b: 1}}}}}}}");
}

TEST_F(QueryPlannerTest, MustFetchWhenNotAllSortKeysAreCoveredByIndex) {
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(fromjson("{a: 1, b: 1}"));

    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {a: {$gt: 0}}, projection: {a: 1, b:1, _id: 0}, "
                 "sort: {b: 1, c: 1}}"));

    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj: {spec: {a: 1, b:1, _id: 0}, node: "
        "{sort: {pattern: {b: 1, c: 1}, limit: 0, type: 'simple', node: "
        "{fetch: {node: {ixscan: "
        "{pattern: {a: 1, b: 1}}}}}}}}}");
    const auto* sort = solns.front()->root()->getFirstNodeByType(STAGE_SORT_SIMPLE).first;
    ASSERT(sort);
    ASSERT_FALSE(static_cast<const SortNode*>(sort)->sortIsCovered);
}

TEST_F(QueryPlannerTest, NoFetchStageWhenProjectionUsesExpressionWithCoveredDependency) {
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(fromjson("{a: 1, b: 1}"));

    runQueryAsCommand(fromjson(
        "{find: 'testns', filter: {a: {$gt: 0}}, projection: {_id: 0, a: {$add: ['$a', 1]}}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj: {spec: {_id: 0, a: {$add: ['$a', 1]}}, node: "
        "{ixscan: {pattern: {a: 1, b: 1}}}}}");
}

TEST_F(QueryPlannerTest,
       NoFetchStageWhenProjectionAssignsExpressionWithCoveredDependencyToUnIndexedField) {
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(fromjson("{a: 1, b: 1}"));

    // Assign the result of the expression to 'x' which has no index.
    runQueryAsCommand(fromjson(
        "{find: 'testns', filter: {a: {$gt: 0}}, projection: {_id: 0, x: {$add: ['$a', 1]}}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj: {spec: {_id: 0, x: {$add: ['$a', 1]}}, node: "
        "{ixscan: {pattern: {a: 1, b: 1}}}}}");
}

TEST_F(QueryPlannerTest, AddsFetchWhenProjectionAssignsToUnindexedDottedField) {
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(fromjson("{a: 1, b: 1}"));

    // Cannot be covered since 'x' may be an array.
    runQueryAsCommand(fromjson(
        "{find: 'testns', filter: {a: {$gt: 0}}, projection: {_id: 0, 'x.y': {$add: ['$a', 1]}}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj: {spec: {_id: 0, 'x.y': {$add: ['$a', 1]}}, node: "
        "{fetch: {node: {ixscan: {pattern: {a: 1, b: 1}}}}}}}");
}

TEST_F(QueryPlannerTest, NoFetchWhenProjectionAssignsToDottedIndexedNonArrayField) {
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(fromjson("{a: 1, b: 1, 'b.c': 1}"));

    // Can be covered since 'b' and 'b.c' are known to not be multikey.
    runQueryAsCommand(fromjson(
        "{find: 'testns', filter: {a: {$gt: 0}}, projection: {_id: 0, 'b.c': {$add: ['$a', 1]}}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj: {spec: {_id: 0, 'b.c': {$add: ['$a', 1]}}, node: "
        "{ixscan: {pattern: {a: 1, b: 1, 'b.c': 1}}}}}");
}

TEST_F(QueryPlannerTest, NoFetchWhenProjectionAssignsToIndexedNonArrayField) {
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(fromjson("{a: 1, b: 1}"));

    // Can be covered since 'b' is known to not be multikey.
    runQueryAsCommand(fromjson(
        "{find: 'testns', filter: {a: {$gt: 0}}, projection: {_id: 0, b: {$add: ['$a', 1]}}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj: {spec: {_id: 0, b: {$add: ['$a', 1]}}, node: "
        "{ixscan: {pattern: {a: 1, b: 1}}}}}");
}

TEST_F(QueryPlannerTest, MustFetchWhenExpressionUsesMultiKeyPath) {
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(fromjson("{a: 1, b: 1}"), MultikeyPaths{{}, {0}});

    // Cannot be covered since 'b' is multikey.
    runQueryAsCommand(fromjson(
        "{find: 'testns', filter: {a: {$gt: 0}}, projection: {_id: 0, x: {$add: ['$b', 1]}}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj: {spec: {_id: 0, x: {$add: ['$b', 1]}}, node: "
        "{fetch: {node: {ixscan: {pattern: {a: 1, b: 1}}}}}}}");
}

TEST_F(QueryPlannerTest, MustFetchWhenExpressionUsesDottedMultiKeyPath) {
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(fromjson("{a: 1, b: 1}"), MultikeyPaths{{}, {0}});

    // Cannot be covered since 'b' is multikey, meaning the result of the expression '$b.c' could
    // result in an array.
    runQueryAsCommand(fromjson(
        "{find: 'testns', filter: {a: {$gt: 0}}, projection: {_id: 0, x: {$add: ['$b.c', 1]}}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj: {spec: {_id: 0, x: {$add: ['$b.c', 1]}}, node: "
        "{fetch: {node: {ixscan: {pattern: {a: 1, b: 1}}}}}}}");
}

TEST_F(QueryPlannerTest, MustFetchWhenExpressionUsesROOT) {
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(fromjson("{a: 1, b: 1}"), MultikeyPaths{{}, {0}});

    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {a: {$gt: 0}}, projection: {_id: 0, x: '$$ROOT'}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj: {spec: {_id: 0, x: '$$ROOT'}, node: "
        "{fetch: {node: {ixscan: {pattern: {a: 1, b: 1}}}}}}}");
}

TEST_F(QueryPlannerTest, PlansForWholeIndexScanWithSortAreGenerated) {
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << 1));
    addIndex(BSON("a" << 1 << "b" << 1));

    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {}, projection: {'b': 1, _id: 0}, sort: {'a': 1}}"));
    assertNumSolutions(2U);
    assertSolutionExists(
        "{proj: {spec: {'b': 1, _id: 0}, node: {ixscan: {pattern: {a: 1, b: 1}}}}}");
    assertSolutionExists(
        "{proj: {spec: {'b': 1, _id: 0}, node: {fetch: {node: {ixscan: {pattern: {a: 1}}}}}}}");
}

TEST_F(QueryPlannerTest, PlansForWholeIndexScanWithSortAreGeneratedOverIdIndex) {
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;

    runQueryAsCommand(fromjson("{find: 'testns', filter: {}, projection: {}, sort: {'_id': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{fetch: {"
        "   node: {ixscan: {"
        "       pattern: {_id: 1}"
        "   }}"
        "}}");
}

// Tests for predicates management for whole index plans generated to satisfy sorting.

TEST_F(QueryPlannerTest, WholeIndexScanForSortPushesDownFilterOnSecondIndexKeyAndAvoidsFetch) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << 1 << "b" << 1));

    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {b: 1}, projection: {'b': 1, _id: 0}, sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj: {spec: {'b': 1, _id: 0}, "
        "   node: {ixscan: {"
        "           filter: {b: 1}, "
        "           pattern: {a: 1, b: 1}"
        "    }}"
        "}}");
}

TEST_F(QueryPlannerTest,
       WholeIndexScanForSortPushesDownFilterOnSecondIndexKeyAndFetchesForProjection) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << 1 << "b" << 1));

    runQueryAsCommand(fromjson("{find: 'testns', filter: {b: 1}, projection: {}, sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{fetch: {"
        "   node: {ixscan: {"
        "       filter: {b: 1}, "
        "       pattern: {a: 1, b: 1}"
        "    }}"
        "}}");
}

TEST_F(QueryPlannerTest, WholeIndexScanForSortFiltersOnFetchIfNotIndexed) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << 1 << "b" << 1));

    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {q: 1}, projection: {'b': 1, _id: 0}, sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj: {spec: {'b': 1, _id: 0}, "
        "   node: {fetch: {"
        "       filter: {q: 1}, "
        "       node: {ixscan: {"
        "           pattern: {a: 1, b: 1}"
        "       }}"
        "   }}"
        "}}");
}

// $and combined predicates

TEST_F(QueryPlannerTest, WholeIndexScanForSortPushesDownAllIndexedANDPredicates) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << 1 << "b" << 1 << "c" << 1));

    runQueryAsCommand(fromjson(
        "{find: 'testns', filter: {b: 1, c: 2}, projection: {'b': 1, _id: 0}, sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj: {spec: {'b': 1, _id: 0}, "
        "   node: {ixscan: {"
        "       filter: {$and: [{b: 1}, {c: 2}]}, "
        "       pattern: {a: 1, b: 1, c: 1}"
        "   }}"
        "}}");
}

TEST_F(QueryPlannerTest, WholeIndexScanForSortKeepsAllUnindexedANDPredicatesInFetch) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << 1 << "b" << 1));

    runQueryAsCommand(fromjson(
        "{find: 'testns', filter: {j: 1, k: 2}, projection: {'b': 1, _id: 0}, sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj: {spec: {'b': 1, _id: 0}, "
        "   node: {fetch: {"
        "       filter: {$and: [{j: 1}, {k: 2}]}, "
        "       node: {ixscan: {"
        "           pattern: {a: 1, b: 1}"
        "       }}"
        "   }}"
        "}}");
}

TEST_F(QueryPlannerTest, WholeIndexScanForSortSpreadsANDQueryPredicatesAmongFetchAndIxscan) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << 1 << "b" << 1));

    runQueryAsCommand(fromjson(
        "{find: 'testns', filter: {b: 1, q: 1}, projection: {'b': 1, _id: 0}, sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj: {spec: {'b': 1, _id: 0}, "
        "   node: {fetch: {"
        "       filter: {q: 1}, "
        "       node: {ixscan: {"
        "           filter: {b: 1}, "
        "           pattern: {a: 1, b: 1}"
        "       }}"
        "   }}"
        "}}");
}

TEST_F(QueryPlannerTest, WholeIndexScanForSortSplitsMultipleIndexedAndMultipleUnindexed) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << 1 << "b" << 1 << "c" << 1));

    // b and c are indexed, j and k are not.
    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {b: 1, c: 2, j: 3, k: 4}, projection: {'b': 1, _id: "
                 "0}, sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj: {spec: {'b': 1, _id: 0}, "
        "   node: {fetch: {"
        "       filter: {$and: [{j: 3}, {k: 4}]}, "
        "       node: {ixscan: {"
        "           filter: {$and: [{b: 1}, {c: 2}]}, "
        "           pattern: {a: 1, b: 1, c: 1}"
        "       }}"
        "   }}"
        "}}");
}

// $or combined predicates tests.

TEST_F(QueryPlannerTest, WholeIndexScanForSortDoesNotOptimizeRootLevelOR) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << 1 << "b" << 1));

    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {$or: [{b: 1}, {j: 1}]}, projection: {'b': 1, _id: 0}, "
                 "sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj: {spec: {'b': 1, _id: 0}, "
        "   node: {fetch: {"
        "       filter: {$or: [{b: 1}, {j: 1}]}, "
        "       node: {ixscan: {"
        "           pattern: {a: 1, b: 1}"
        "       }}"
        "   }}"
        "}}");
}

// Nested combined predicates tests.

TEST_F(QueryPlannerTest, WholeIndexScanForSortKeepsORInsideANDInFetchWhenNotAllChildrenIndexed) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << 1 << "b" << 1 << "c" << 1));

    // The OR has one indexed and one unindexed child, so the whole OR stays in FETCH.
    // b:1 is indexed and pushed to IXSCAN.
    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {b: 1, $or: [{c: 2}, {j: 1}]}, projection: {'b': 1, "
                 "_id: 0}, sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj: {spec: {'b': 1, _id: 0}, "
        "   node: {fetch: {"
        "       filter: {$or: [{c: 2}, {j: 1}]}, "
        "       node: {ixscan: {"
        "           filter: {b: 1}, "
        "           pattern: {a: 1, b: 1, c: 1}"
        "       }}"
        "   }}"
        "}}");
}

TEST_F(QueryPlannerTest, WholeIndexScanForSortKeepsORWithAllUnindexedChildrenInFetch) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << 1 << "b" << 1 << "c" << 1));

    // The OR has all unindexed children (j and k are not in the index).
    // The whole OR stays in FETCH. b:1 is indexed and pushed to IXSCAN.
    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {b: 1, $or: [{j: 2}, {k: 3}]}, projection: {'b': 1, "
                 "_id: 0}, sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj: {spec: {'b': 1, _id: 0}, "
        "   node: {fetch: {"
        "       filter: {$or: [{j: 2}, {k: 3}]}, "
        "       node: {ixscan: {"
        "           filter: {b: 1}, "
        "           pattern: {a: 1, b: 1, c: 1}"
        "       }}"
        "   }}"
        "}}");
}

TEST_F(QueryPlannerTest, WholeIndexScanForSortFullyPushesORWithAllIndexedChildrenIntoIxscan) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << 1 << "b" << 1 << "c" << 1 << "d" << 1));

    // The OR has all indexed children (b and c are in the index).
    // The whole OR is pushed down to IXSCAN. No FETCH needed.
    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {b: 1, $or: [{c: 2}, {d: 3}]}, projection: {'b': 1, "
                 "_id: 0}, sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj: {spec: {'b': 1, _id: 0}, "
        "   node: {ixscan: {"
        "       filter: {b: 1, $or: [{c: 2}, {d: 3}]}, "
        "       pattern: {a: 1, b: 1, c: 1, d: 1}"
        "   }}"
        "}}");
}

TEST_F(QueryPlannerTest,
       WholeIndexScanForSortDoesSpreadNestedANDQueryPredicatesAmongFetchAndIxscan) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << 1 << "b" << 1 << "c" << 1));

    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {b: 1, $and: [{c: 2}, {j: 1}]}, projection: {'b': 1, "
                 "_id: 0}, sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj: {spec: {'b': 1, _id: 0}, "
        "   node: {fetch: {"
        "       filter: {j: 1}, "
        "       node: {ixscan: {"
        "           filter: {$and: [{c: 2}, {b: 1}]},"
        "           pattern: {a: 1, b: 1, c: 1}"
        "       }}"
        "   }}"
        "}}");
}

TEST_F(QueryPlannerTest,
       WholeIndexScanForSortDoesNotSpreadNestedNORQueryPredicatesAmongFetchAndIxscan) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << 1 << "b" << 1 << "c" << 1));

    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {b: 1, $nor: [{c: 2}, {j: 1}]}, projection: {'b': 1, "
                 "_id: 0}, sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj: {spec: {'b': 1, _id: 0}, "
        "   node: {fetch: {"
        "       filter: {j: {$ne: 1}}, "
        "       node: {ixscan: {"
        "           filter: {b: 1, c: {$ne: 2}}, "
        "           pattern: {a: 1, b: 1, c: 1}"
        "       }}"
        "   }}"
        "}}");
}

// Negative predicates tests.

TEST_F(QueryPlannerTest, WholeIndexScanForSortPushesDownNegativeFilterIfFullyIndexed) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << 1 << "b" << 1));

    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {b: {$ne: 1}}, projection: {'b': 1, "
                 "_id: 0}, sort: {'a': 1, 'b': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj:{ "
        "   spec: {'b': 1, _id: 0},"
        "   node: {ixscan: {"
        "       filter: {b: {$ne: 1}}, "
        "       pattern: {a: 1, b: 1}"
        "   }}"
        "}}");
}

TEST_F(QueryPlannerTest, WholeIndexScanForSortKeepsNOTOfUnindexedFieldInFetch) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << 1 << "b" << 1));

    // NOT on an unindexed field → stays in FETCH.
    runQueryAsCommand(fromjson(
        "{find: 'testns', filter: {j: {$ne: 5}}, projection: {'b': 1, _id: 0}, sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj: {spec: {'b': 1, _id: 0}, "
        "   node: {fetch: {"
        "       filter: {j: {$ne: 5}}, "
        "       node: {ixscan: {"
        "           pattern: {a: 1, b: 1}"
        "       }}"
        "   }}"
        "}}");
}

TEST_F(QueryPlannerTest, WholeIndexScanForSortPushesDownNOTOnIndexedAndKeepsNOTOnUnindexed) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << 1 << "b" << 1));

    // NOT(indexed) is pushed, NOT(unindexed) stays in FETCH.
    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {b: {$ne: 1}, j: {$ne: 2}}, projection: {'b': 1, _id: "
                 "0}, sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj: {spec: {'b': 1, _id: 0}, "
        "   node: {fetch: {"
        "       filter: {j: {$ne: 2}}, "
        "       node: {ixscan: {"
        "           filter: {b: {$ne: 1}}, "
        "           pattern: {a: 1, b: 1}"
        "       }}"
        "   }}"
        "}}");
}

TEST_F(QueryPlannerTest, WholeIndexScanForSortNORAtRootLevelWithAllIndexedStaysInFetch) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << 1 << "b" << 1 << "c" << 1));

    // Rooted $nor is not normalized to AND(NOT, NOT) at root level, and index tagging does
    // not descend into the NOR children. The entire NOR is treated as unindexed and stays in
    // FETCH.
    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {$nor: [{b: 1}, {c: 2}]}, projection: {'b': 1, _id: "
                 "0}, sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj: {spec: {'b': 1, _id: 0}, "
        "   node: {fetch: {"
        "       filter: {$nor: [{b: 1}, {c: 2}]}, "
        "       node: {ixscan: {"
        "           pattern: {a: 1, b: 1, c: 1}"
        "       }}"
        "   }}"
        "}}");
}

TEST_F(QueryPlannerTest, WholeIndexScanForSortPushesDownNinOnIndexedField) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << 1 << "b" << 1));

    // $nin on an indexed field is equivalent to NOT($in), which is safe to pushdown.
    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {b: {$nin: [1, 2, 3]}}, projection: {'b': 1, _id: 0}, "
                 "sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj: {spec: {'b': 1, _id: 0}, "
        "   node: {ixscan: {"
        "       filter: {b: {$nin: [1, 2, 3]}}, "
        "       pattern: {a: 1, b: 1}"
        "   }}"
        "}}");
}

// Unsupported scenarios: Special index types, timeseries and non matching collations.

TEST_F(QueryPlannerTest,
       WholeIndexScanForSortIsNotUsedWithPartialIndexesThatDoNotSupersetTheFilter) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    auto filter = fromjson("{a: {$gt: 0}}");
    auto expr = parseMatchExpression(filter);
    addIndex(BSON("a" << 1 << "b" << 1), expr.get());

    ASSERT_EQ(2, params.mainCollectionInfo.indexes.size());
    ASSERT_TRUE(params.mainCollectionInfo.indexes[1].filterExpr != nullptr);

    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {b: 1}, projection: {'b': 1, _id: 0}, sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj:{ "
        "   spec: {'b': 1, _id: 0},"
        "   node: {sort: {"
        "       limit: 0,"
        "       pattern: {a: 1},"
        "       node: {cscan: {"
        "           dir: 1"
        "       }}"
        "   }}"
        "}}");
}

TEST_F(
    QueryPlannerTest,
    WholeIndexScanForSortPushesFilterDownAndAvoidsFetchWithPartialIndexThatSupersetsTheGivenFilter) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    auto filter = fromjson("{b: {$gt: 0}}");
    auto expr = parseMatchExpression(filter);
    addIndex(BSON("a" << 1 << "b" << 1), expr.get());

    ASSERT_EQ(2, params.mainCollectionInfo.indexes.size());
    ASSERT_TRUE(params.mainCollectionInfo.indexes[1].filterExpr != nullptr);

    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {b: 1}, projection: {'b': 1, _id: 0}, sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj: {spec: {'b': 1, _id: 0}, "
        "   node: {ixscan: {"
        "       filter: {b: 1}, "
        "       pattern: {a: 1, b: 1}"
        "   }}"
        "}}");
}

TEST_F(QueryPlannerTest, WholeIndexScanForSortIsNotUsedWithSparseIndexes) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << 1 << "b" << 1), false, true);

    ASSERT_EQ(2, params.mainCollectionInfo.indexes.size());
    ASSERT_TRUE(params.mainCollectionInfo.indexes[1].sparse);

    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {b: 1}, projection: {'b': 1, _id: 0}, sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj:{ "
        "   spec: {'b': 1, _id: 0},"
        "   node: {sort: {"
        "       limit: 0,"
        "       pattern: {a: 1},"
        "       node: {cscan: {"
        "           dir: 1"
        "       }}"
        "   }}"
        "}}");
}

TEST_F(QueryPlannerTest, WholeIndexScanForSortDoesNotPushPredicatesDownWithMultikeyIndexes) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << 1 << "b" << 1), true);

    ASSERT_EQ(2, params.mainCollectionInfo.indexes.size());
    ASSERT_TRUE(params.mainCollectionInfo.indexes[1].multikey);

    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {b: 1}, projection: {'b': 1, _id: 0}, sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj: {spec: {'b': 1, _id: 0}, "
        "   node: {sort: {"
        "           pattern: {a: 1},"
        "           limit: 0, "
        "           node: {fetch: {"
        "               filter: {b: 1}, "
        "               node: {ixscan: {"
        "                   pattern: {a: 1, b: 1}"
        "               }}"
        "           }}"
        "    }}"
        "}}");
}

TEST_F(QueryPlannerTest, WildcardIndexIsNotUsedToProvideSort) {
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    BSONObj keyPattern = BSON("a" << 1 << "$**" << 1);
    auto wildcardProjection = WildcardKeyGenerator::createProjectionExecutor(keyPattern, {});
    IndexEntry entry{
        keyPattern,
        IndexType::INDEX_WILDCARD,
        IndexConfig::kLatestIndexVersion,
        false,
        {},
        {},
        true,   // sparse. Wildcard indexes are always sparse.
        false,  // unique
        // Add the position to the name so we have a unique set of index names.
        IndexEntry::Identifier{"hari_king_of_the_stove" +
                               std::to_string(params.mainCollectionInfo.indexes.size())},
        BSONObj(),
        &wildcardProjection};
    addIndex(entry);

    ASSERT_EQ(2, params.mainCollectionInfo.indexes.size());
    ASSERT_EQ(IndexType::INDEX_WILDCARD, params.mainCollectionInfo.indexes[1].type);

    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {b: 1}, projection: {'b': 1, _id: 0}, sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj:{ "
        "   spec: {'b': 1, _id: 0},"
        "   node: {sort: {"
        "       limit: 0,"
        "       pattern: {a: 1},"
        "       node: {cscan: {"
        "           dir: 1"
        "       }}"
        "   }}"
        "}}");
}

TEST_F(QueryPlannerTest, ColumnarIndexIsNotUsedToProvideSort) {
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << IndexNames::COLUMN));

    ASSERT_EQ(2, params.mainCollectionInfo.indexes.size());
    ASSERT_EQ(IndexType::INDEX_COLUMN, params.mainCollectionInfo.indexes[1].type);

    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {b: 1}, projection: {'b': 1, _id: 0}, sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj:{ "
        "   spec: {'b': 1, _id: 0},"
        "   node: {sort: {"
        "       limit: 0,"
        "       pattern: {a: 1},"
        "       node: {cscan: {"
        "           dir: 1"
        "       }}"
        "   }}"
        "}}");
}

TEST_F(QueryPlannerTest, WholeIndexScanForSortIsNotUsedWith2DIndexes) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << IndexNames::GEO_2D));

    ASSERT_EQ(2, params.mainCollectionInfo.indexes.size());
    ASSERT_EQ(IndexType::INDEX_2D, params.mainCollectionInfo.indexes[1].type);

    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {b: 1}, projection: {'b': 1, _id: 0}, sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj:{ "
        "   spec: {'b': 1, _id: 0},"
        "   node: {sort: {"
        "       limit: 0,"
        "       pattern: {a: 1},"
        "       node: {cscan: {"
        "           dir: 1"
        "       }}"
        "   }}"
        "}}");
}

TEST_F(QueryPlannerTest, WholeIndexScanForSortIsNotUsedWithEncryptedRangeIndexes) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << IndexNames::ENCRYPTED_RANGE));

    ASSERT_EQ(2, params.mainCollectionInfo.indexes.size());
    ASSERT_EQ(IndexType::INDEX_ENCRYPTED_RANGE, params.mainCollectionInfo.indexes[1].type);

    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {b: 1}, projection: {'b': 1, _id: 0}, sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj:{ "
        "   spec: {'b': 1, _id: 0},"
        "   node: {sort: {"
        "       limit: 0,"
        "       pattern: {a: 1},"
        "       node: {cscan: {"
        "           dir: 1"
        "       }}"
        "   }}"
        "}}");
}

TEST_F(QueryPlannerTest, WholeIndexScanForSortIsNotUsedWithHaystackIndexes) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << IndexNames::GEO_HAYSTACK));

    ASSERT_EQ(2, params.mainCollectionInfo.indexes.size());
    ASSERT_EQ(IndexType::INDEX_HAYSTACK, params.mainCollectionInfo.indexes[1].type);

    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {b: 1}, projection: {'b': 1, _id: 0}, sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj:{ "
        "   spec: {'b': 1, _id: 0},"
        "   node: {sort: {"
        "       limit: 0,"
        "       pattern: {a: 1},"
        "       node: {cscan: {"
        "           dir: 1"
        "       }}"
        "   }}"
        "}}");
}

TEST_F(QueryPlannerTest, WholeIndexScanForSortIsNotUsedWith2DSphereIndexes) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << IndexNames::GEO_2DSPHERE));

    ASSERT_EQ(2, params.mainCollectionInfo.indexes.size());
    ASSERT_EQ(IndexType::INDEX_2DSPHERE, params.mainCollectionInfo.indexes[1].type);

    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {b: 1}, projection: {'b': 1, _id: 0}, sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj:{ "
        "   spec: {'b': 1, _id: 0},"
        "   node: {sort: {"
        "       limit: 0,"
        "       pattern: {a: 1},"
        "       node: {cscan: {"
        "           dir: 1"
        "       }}"
        "   }}"
        "}}");
}

TEST_F(QueryPlannerTest, WholeIndexScanForSortIsNotUsedWith2DSphereBucketIndexes) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << IndexNames::GEO_2DSPHERE_BUCKET));

    ASSERT_EQ(2, params.mainCollectionInfo.indexes.size());
    ASSERT_EQ(IndexType::INDEX_2DSPHERE_BUCKET, params.mainCollectionInfo.indexes[1].type);

    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {b: 1}, projection: {'b': 1, _id: 0}, sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj:{ "
        "   spec: {'b': 1, _id: 0},"
        "   node: {sort: {"
        "       limit: 0,"
        "       pattern: {a: 1},"
        "       node: {cscan: {"
        "           dir: 1"
        "       }}"
        "   }}"
        "}}");
}

TEST_F(QueryPlannerTest, WholeIndexScanForSortIsNotUsedWithTextIndexes) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << IndexNames::TEXT));

    ASSERT_EQ(2, params.mainCollectionInfo.indexes.size());
    ASSERT_EQ(IndexType::INDEX_TEXT, params.mainCollectionInfo.indexes[1].type);

    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {b: 1}, projection: {'b': 1, _id: 0}, sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj:{ "
        "   spec: {'b': 1, _id: 0},"
        "   node: {sort: {"
        "       limit: 0,"
        "       pattern: {a: 1},"
        "       node: {cscan: {"
        "           dir: 1"
        "       }}"
        "   }}"
        "}}");
}

TEST_F(QueryPlannerTest, WholeIndexScanForSortIsNotUsedWithHashedIndexes) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << IndexNames::HASHED));

    ASSERT_EQ(2, params.mainCollectionInfo.indexes.size());
    ASSERT_EQ(IndexType::INDEX_HASHED, params.mainCollectionInfo.indexes[1].type);

    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {b: 1}, projection: {'b': 1, _id: 0}, sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj:{ "
        "   spec: {'b': 1, _id: 0},"
        "   node: {sort: {"
        "       limit: 0,"
        "       pattern: {a: 1},"
        "       node: {cscan: {"
        "           dir: 1"
        "       }}"
        "   }}"
        "}}");
}

TEST_F(QueryPlannerTest, WholeIndexScanForSortDoesNotPushfilterDownWithTimeseriesCollection) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    params.mainCollectionInfo.stats.isTimeseries = true;
    addIndex(BSON("a" << 1 << "b" << 1));

    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {b: 1}, projection: {'b': 1, _id: 0}, sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj: {spec: {'b': 1, _id: 0}, "
        "   node: {fetch: {"
        "       filter: {b: 1}, "
        "       node: {ixscan: {"
        "           pattern: {a: 1, b: 1}"
        "       }}"
        "    }}"
        "}}");
}

TEST_F(QueryPlannerTest,
       WholeIndexScanForSortDoesNotPushFilterDownWithNonMatchingIndexAndQueryCollations) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    CollatorInterfaceMock collator(CollatorInterfaceMock::MockType::kReverseString);
    addIndex(BSON("a" << 1 << "b" << 1), &collator);

    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {b: 1}, projection: {'b': 1, _id: 0}, sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj:{ "
        "   spec: {'b': 1, _id: 0},"
        "   node: {sort: {"
        "       limit: 0,"
        "       pattern: {a: 1},"
        "       node: {cscan: {"
        "           dir: 1"
        "       }}"
        "   }}"
        "}}");
}

TEST_F(QueryPlannerTest, WholeIndexScanForSortKeepsStringInInFetchWithMatchingCollatedIndex) {
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    CollatorInterfaceMock collator(CollatorInterfaceMock::MockType::kReverseString);
    addIndex(BSON("a" << 1 << "b" << 1), &collator);

    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {b: {$in: ['x', 'y']}}, collation: {locale: 'reverse'}, "
                 "sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{fetch: {"
        "   filter: {b: {$in: ['x', 'y']}}, "
        "   collation: {locale: 'reverse'}, "
        "   node: {ixscan: {"
        "       pattern: {a: 1, b: 1}"
        "   }}"
        "}}");
}

// Existence checking predicates need fetching since indexes cannot distinguish between null and non
// existing.

TEST_F(QueryPlannerTest, WholeIndexScanForSortDoesNotPushDownExistsFilter) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << 1 << "b" << 1));

    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {b: {$exists: true}}, projection: {'b': 1, _id: 0}, "
                 "sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj: {spec: {'b': 1, _id: 0}, "
        "   node: {fetch: {"
        "       filter: {b: {$exists: true}}, "
        "       node: {ixscan: {"
        "           pattern: {a: 1, b: 1}"
        "       }}"
        "   }}"
        "}}");
}

TEST_F(QueryPlannerTest, WholeIndexScanForSortDoesNotPushDownNegatedExistsFilter) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << 1 << "b" << 1));

    runQueryAsCommand(fromjson(
        "{find: 'testns', filter: {b: {$not: {$exists: true}}}, projection: {'b': 1, _id: 0}, "
        "sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj: {spec: {'b': 1, _id: 0}, "
        "   node: {fetch: {"
        "       filter: {b: {$not: {$exists: true}}}, "
        "       node: {ixscan: {"
        "           pattern: {a: 1, b: 1}"
        "       }}"
        "   }}"
        "}}");
}

TEST_F(QueryPlannerTest, WholeIndexScanForSortKeepsNegativeFilterForFetchIfNotIndexed) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << 1 << "b" << 1));

    runQueryAsCommand(fromjson(
        "{find: 'testns', filter: {q: {$not: {$exists: false}}}, projection: {'b': 1, _id: 0}, "
        "sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj:{ spec: {'b': 1, _id: 0},"
        "   node: {fetch: {"
        "       filter: {q: {$not: {$exists: false}}},"
        "       node: {ixscan: {"
        "           pattern: {a: 1, b: 1}"
        "       }}"
        "   }}"
        "}}");
}

TEST_F(QueryPlannerTest, WholeIndexScanForSortDoesNotPushDownTypeNullFilter) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << 1 << "b" << 1));

    // type 10 is null type. Not safe to be pushed down to IXSCAN stage.
    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {b: {$type: 10}}, projection: {'b': 1, _id: 0}, sort: "
                 "{'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj: {spec: {'b': 1, _id: 0}, "
        "   node: {fetch: {"
        "       filter: {b: {$type: 10}}, "
        "       node: {ixscan: {"
        "           pattern: {a: 1, b: 1}"
        "       }}"
        "   }}"
        "}}");
}

TEST_F(QueryPlannerTest, WholeIndexScanForSortDoesNotPushDownTypeNullFilterNegated) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << 1 << "b" << 1));

    // type null is index unsafe. Wrapping NOT inherits it hence staying in fetch.
    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {b: {$not: {$type: 10}}}, projection: {'b': 1, _id: "
                 "0}, sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj: {spec: {'b': 1, _id: 0}, "
        "   node: {fetch: {"
        "       filter: {b: {$not: {$type: 10}}}, "
        "       node: {ixscan: {"
        "           pattern: {a: 1, b: 1}"
        "       }}"
        "   }}"
        "}}");
}

TEST_F(QueryPlannerTest, WholeIndexScanForSortDoesPushDownTypeStringFilter) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << 1 << "b" << 1));

    // Type 2 is string. Safe to be pushed down.
    runQueryAsCommand(fromjson(
        "{find: 'testns', filter: {b: {$type: 2}}, projection: {'b': 1, _id: 0}, sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj: {spec: {'b': 1, _id: 0}, "
        "   node: {ixscan: {"
        "       filter: {b: {$type: 2}}, "
        "       pattern: {a: 1, b: 1}"
        "   }}"
        "}}");
}

TEST_F(QueryPlannerTest, WholeIndexScanForSortSplitsExistsFromIndexedInAND) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << 1 << "b" << 1 << "c" << 1));

    // $exists is index-unsafe. b:1 is pushed down, $exists stays in FETCH.
    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {b: 1, c: {$exists: true}}, projection: {'b': 1, _id: "
                 "0}, sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj: {spec: {'b': 1, _id: 0}, "
        "   node: {fetch: {"
        "       filter: {c: {$exists: true}}, "
        "       node: {ixscan: {"
        "           filter: {b: 1}, "
        "           pattern: {a: 1, b: 1, c: 1}"
        "       }}"
        "   }}"
        "}}");
}

TEST_F(QueryPlannerTest, WholeIndexScanForSortSplitsTypeNullFromIndexedInAND) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << 1 << "b" << 1 << "c" << 1));

    // $type: 10 (null) is index-unsafe. b:1 is pushed down, $type stays in FETCH.
    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {b: 1, c: {$type: 10}}, projection: {'b': 1, _id: 0}, "
                 "sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj: {spec: {'b': 1, _id: 0}, "
        "   node: {fetch: {"
        "       filter: {c: {$type: 10}}, "
        "       node: {ixscan: {"
        "           filter: {b: 1}, "
        "           pattern: {a: 1, b: 1, c: 1}"
        "       }}"
        "   }}"
        "}}");
}

TEST_F(QueryPlannerTest, WholeIndexScanForSortSplitsNOTExistsFromIndexedInAND) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << 1 << "b" << 1 << "c" << 1));

    // NOT($exists) wraps an index-unsafe predicate. b:1 is pushed, NOT($exists) stays.
    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {b: 1, c: {$not: {$exists: true}}}, projection: {'b': "
                 "1, _id: 0}, sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj: {spec: {'b': 1, _id: 0}, "
        "   node: {fetch: {"
        "       filter: {c: {$not: {$exists: true}}}, "
        "       node: {ixscan: {"
        "           filter: {b: 1}, "
        "           pattern: {a: 1, b: 1, c: 1}"
        "       }}"
        "   }}"
        "}}");
}

TEST_F(QueryPlannerTest, WholeIndexScanForSortSplitsNOTIndexedSafeAndNOTExists) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << 1 << "b" << 1 << "c" << 1));

    // NOT(b:1) is indexed+safe -> pushed to IXSCAN. NOT($exists) is unsafe -> stays in FETCH.
    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {b: {$ne: 1}, c: {$not: {$exists: true}}}, projection: "
                 "{'b': 1, _id: 0}, sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj: {spec: {'b': 1, _id: 0}, "
        "   node: {fetch: {"
        "       filter: {c: {$not: {$exists: true}}}, "
        "       node: {ixscan: {"
        "           filter: {b: {$ne: 1}}, "
        "           pattern: {a: 1, b: 1, c: 1}"
        "       }}"
        "   }}"
        "}}");
}

TEST_F(QueryPlannerTest, WholeIndexScanForSortKeepsBothExistsAndTypeNullInFetch) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << 1 << "b" << 1 << "c" << 1));

    // Both $exists and $type:null are index-unsafe so both stay in FETCH, nothing pushed.
    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {b: {$exists: true}, c: {$type: 10}}, projection: "
                 "{'b': 1, _id: 0}, sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj: {spec: {'b': 1, _id: 0}, "
        "   node: {fetch: {"
        "       filter: {$and: [{b: {$exists: true}}, {c: {$type: 10}}]}, "
        "       node: {ixscan: {"
        "           pattern: {a: 1, b: 1, c: 1}"
        "       }}"
        "   }}"
        "}}");
}

TEST_F(QueryPlannerTest, WholeIndexScanForSortPushesNullEqualityToIxscan) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << 1 << "b" << 1));

    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {b: null}, projection: "
                 "{'b': 1, _id: 0}, sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj: {spec: {'b': 1, _id: 0}, "
        "   node: {ixscan: {"
        "       filter: {b: null}, "
        "       pattern: {a: 1, b: 1}"
        "   }}"
        "}}");
}

TEST_F(QueryPlannerTest, WholeIndexScanForSortPushesNullIneEqualityToIxscan) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << 1 << "b" << 1));

    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {b: {$ne: null}}, projection: "
                 "{'b': 1, _id: 0}, sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj: {spec: {'b': 1, _id: 0}, "
        "   node: {ixscan: {"
        "       filter: {b: {$ne: null}}, "
        "       pattern: {a: 1, b: 1}"
        "   }}"
        "}}");
}

TEST_F(QueryPlannerTest, WholeIndexScanForSortPushesNullInToIxscan) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << 1 << "b" << 1));

    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {b: {$in: [1, null]}}, projection: "
                 "{'b': 1, _id: 0}, sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj: {spec: {'b': 1, _id: 0}, "
        "   node: {ixscan: {"
        "       filter: {b: {$in: [1, null] }}, "
        "       pattern: {a: 1, b: 1}"
        "   }}"
        "}}");
}

// $elemMatch tests.

// TODO. This one can be pushed down to the index.
TEST_F(QueryPlannerTest, WholeIndexScanForSortElemMatchValueOnIndexedFieldIsKeptInFetch) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << 1 << "b" << 1));

    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {b: {$elemMatch: {$gt: 5}}}, projection: "
                 "{'b': 1, _id: 0}, sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj: {spec: {'b': 1, _id: 0}, "
        "   node: {fetch: {"
        "       filter: {b: {$elemMatch: {$gt: 5}}}, "
        "       node: {ixscan: {"
        "           filter: null, "
        "           pattern: {a: 1, b: 1}"
        "       }}"
        "   }}"
        "}}");
}

TEST_F(QueryPlannerTest, WholeIndexScanForSortElemMatchObjectOnIndexedFieldIsKeptInFetch) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << 1 << "b.x" << 1));

    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {b: {$elemMatch: {x: 5}}}, projection: "
                 "{'b.x': 1, _id: 0}, sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj: {spec: {'b.x': 1, _id: 0}, "
        "   node: {fetch: {"
        "       filter: {b: {$elemMatch: {x: 5}}}, "
        "       node: {ixscan: {"
        "           filter: null, "
        "           pattern: {a: 1, 'b.x': 1}"
        "       }}"
        "   }}"
        "}}");
}

TEST_F(QueryPlannerTest, WholeIndexScanForSortElemMatchOnUnindexedField) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << 1 << "b" << 1));

    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {c: {$elemMatch: {$gt: 5}}}, "
                 "sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{fetch: {"
        "   filter: {c: {$elemMatch: {$gt: 5}}}, "
        "   node: {ixscan: {"
        "       filter: null, "
        "       pattern: {a: 1, b: 1}"
        "   }}"
        "}}");
}

TEST_F(QueryPlannerTest, WholeIndexScanForSortElemMatchObjectWithIndexedChildrenNotPushedToIxscan) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", true};
    // Regression test for the index13.js failure (Location17409): $elemMatch on 'a.b' with
    // index {a: 1, "a.b.x": 1, "a.b.y": 1}. Even though the $elemMatch's children reference
    // indexed fields (a.b.x, a.b.y), field 'a.b' itself is not in the index, so the
    // $elemMatch cannot be evaluated on the IXSCAN.
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << 1 << "a.b.x" << 1 << "a.b.y" << 1));

    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {'a.b': {$elemMatch: {x: 1, y: 1}}}, "
                 "sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{fetch: {"
        "   filter: {'a.b': {$elemMatch: {x: 1, y: 1}}},"
        "   node: {ixscan: {"
        "       filter: null,"
        "       pattern: {a: 1, 'a.b.x': 1, 'a.b.y': 1}"
        "   }}"
        "}}");
}

TEST_F(QueryPlannerTest, WholeIndexScanForSortWithPushdownDisabledKeepsWholeFilterInFetch) {
    QueryKnobGuardForTest pushdownFilterToIxscanForSort{
        opCtx.get(), "internalQueryPlannerPushdownFilterToIxscanForSort", false};
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << 1 << "b" << 1));

    // With pushdown disabled, the entire filter stays in FETCH and the IXSCAN has no filter
    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {b: 1}, projection: {'b': 1, _id: 0}, sort: {'a': 1}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{proj: {spec: {'b': 1, _id: 0}, "
        "   node: {fetch: {"
        "       filter: {b: 1}, "
        "       node: {ixscan: {"
        "           filter: null, "
        "           pattern: {a: 1, b: 1}"
        "       }}"
        "   }}"
        "}}");
}


}  // namespace
}  // namespace mongo
