/**
 * Verifies the behavior of parallel collection scans, and of collection scans which stay serial for
 * a particular reason.
 *
 * @tags: [
 * requires_sbe,
 * ]
 */

import {after, afterEach, before, describe, it} from "jstests/libs/mochalite.js";
import {getQueryPlanners, getWinningPlanFromExplain} from "jstests/libs/query/analyze_plan.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";
import {QuerySettingsUtils} from "jstests/libs/query/query_settings_utils.js";

const kParallelParams = {
    internalQueryFrameworkControl: "trySbeEngine",
    internalQueryEnableParallelQuery: true,
    internalQueryMaxDegreeOfParallelism: 4,
    internalQueryParallelQueryMinCollectionSizeBytes: 0,
};
const kNumDocs = 10;
const kCollName = jsTestName();
const kFilter = {a: {$gte: 0}};
const kFindCmd = {find: kCollName, filter: kFilter};
const kDocs = Array.from({length: kNumDocs}, (_, i) => ({_id: i, a: i}));

function exhaustCursor(db, cmd) {
    const cursor = new DBCommandCursor(db, db.runCommand(cmd));
    try {
        return cursor.toArray();
    } finally {
        cursor.close();
    }
}

function explainParallelPlanner(db, cmd) {
    const explain = assert.commandWorked(db.runCommand({explain: cmd, verbosity: "queryPlanner"}));
    const planners = getQueryPlanners(explain);
    assert.eq(1, planners.length, "expected a single queryPlanner section", {explain});
    return planners[0].parallelPlanner;
}

function assertSerialPlan(db, cmd, reason) {
    assert.docEq(
        {decision: "serial", reason},
        explainParallelPlanner(db, cmd),
        "unexpected parallelPlanner",
        {cmd},
    );
}

function withCollection(db, name, options, runTest) {
    const coll = db.getCollection(name);
    assert.commandWorked(db.createCollection(name, options));
    try {
        assert.commandWorked(coll.insert(kDocs));
        runTest(coll);
    } finally {
        assert(coll.drop());
    }
}

describe("gating of parallel collection scans", function () {
    let conn;
    let db;
    let coll;

    function setParams(params) {
        assert.commandWorked(db.adminCommand({setParameter: 1, ...params}));
    }

    before(function () {
        conn = MongoRunner.runMongod({
            setParameter: {...kParallelParams},
        });
        db = conn.getDB(jsTestName());
        coll = db[kCollName];
        assert.commandWorked(coll.insert(kDocs));
    });

    afterEach(function () {
        setParams(kParallelParams);
    });

    after(function () {
        MongoRunner.stopMongod(conn);
    });

    describe("when the query knobs or engine rule out a parallel plan", function () {
        it("omits the section when the parallel planner never runs", function () {
            // The parallel planner only runs on the SBE lowering path, so a query the classic
            // engine plans has no decision to report at all.
            setParams({internalQueryFrameworkControl: "forceClassicEngine"});
            assert.eq(
                undefined,
                explainParallelPlanner(db, kFindCmd),
                "expected no parallelPlanner section under the classic engine",
            );
            assert.eq(kNumDocs, exhaustCursor(db, kFindCmd).length);
        });

        it("omits the section when parallel query is disabled", function () {
            // TODO SERVER-139183 Report the section unconditionally, as a queryKnob decision here.
            setParams({internalQueryEnableParallelQuery: false});
            assert.eq(
                undefined,
                explainParallelPlanner(db, kFindCmd),
                "expected no parallelPlanner section while parallel query is disabled",
            );
            assert.eq(kNumDocs, exhaustCursor(db, kFindCmd).length);
        });

        it("stays serial when max DOP is 1", function () {
            setParams({internalQueryMaxDegreeOfParallelism: 1});
            assertSerialPlan(db, kFindCmd, "queryKnob");
        });

        it("omits the section for a tailable cursor on a capped collection", function () {
            withCollection(db, "capped", {capped: true, size: 1024 * 1024}, (c) => {
                const cmd = {find: c.getName(), filter: kFilter, tailable: true};
                // A tailable scan never reaches the SBE lowering path, so the parallel planner has
                // no decision to report.
                assert.eq(
                    undefined,
                    explainParallelPlanner(db, cmd),
                    "expected no parallelPlanner section for a tailable scan",
                    {cmd},
                );
                assert.eq(kNumDocs, exhaustCursor(db, cmd).length);
            });
        });
    });

    describe("when the collection cannot be parallelized", function () {
        it("reports a collection below the minimum size", function () {
            setParams({internalQueryParallelQueryMinCollectionSizeBytes: 1024 * 1024 * 1024});
            assertSerialPlan(db, kFindCmd, "collectionSize");
        });

        it("reports a capped collection", function () {
            withCollection(db, "capped", {capped: true, size: 4096}, (capped) =>
                assertSerialPlan(
                    db,
                    {find: capped.getName(), filter: kFilter},
                    "requestedNaturalOrder",
                ),
            );
        });

        it("omits the section for a missing collection", function () {
            // A missing collection is answered with an EOF plan, which never reaches the parallel
            // planner.
            const cmd = {find: "missingColl", filter: kFilter};
            assert.eq(
                undefined,
                explainParallelPlanner(db, cmd),
                "expected no parallelPlanner section",
                {cmd},
            );
            assert.eq([], exhaustCursor(db, cmd));
        });
    });

    describe("when there is no viable parallel plan", function () {
        it("reports singleBatch", function () {
            assertSerialPlan(db, {...kFindCmd, singleBatch: true}, "singleBatch");
        });

        it("reports a forward $natural hint", function () {
            assertSerialPlan(db, {...kFindCmd, hint: {$natural: 1}}, "requestedNaturalOrder");
        });

        it("reports a backward $natural hint", function () {
            // The requested order is checked before the shape of the plan, so this is reported
            // even though a backward scan has no parallel prefix either.
            assertSerialPlan(db, {...kFindCmd, hint: {$natural: -1}}, "requestedNaturalOrder");
        });

        it("reports a forward $natural sort", function () {
            assertSerialPlan(db, {...kFindCmd, sort: {$natural: 1}}, "requestedNaturalOrder");
        });

        it("reports a backward $natural sort", function () {
            assertSerialPlan(db, {...kFindCmd, sort: {$natural: -1}}, "requestedNaturalOrder");
        });

        it("reports a limit, a skip, or a sort with a limit", function () {
            for (const stages of [
                {limit: 3},
                {skip: 3},
                {skip: 2, limit: 3},
                {sort: {a: -1}, limit: 3},
            ]) {
                assertSerialPlan(db, {...kFindCmd, ...stages}, "unsupportedNode");
            }
        });

        it("reports a stage pushed down as a pipeline extension", function () {
            // TODO SERVER-138512 Support for plans with extended stages.
            const cmd = {
                aggregate: coll.getName(),
                pipeline: [{$group: {_id: "$a", n: {$sum: 1}}}],
                cursor: {},
            };
            assertSerialPlan(db, cmd, "unsupportedNode");
        });
    });

    describe("when a parallel plan is built", function () {
        it("chooses a parallel collscan if all heuristic gates pass", function () {
            const planner = explainParallelPlanner(db, kFindCmd);
            assert.neq(undefined, planner, "expected a parallelPlanner section");
            assert.eq("parallel", planner.decision, "unexpected decision", {planner});
            assert.eq("passedHeuristicGates", planner.reason, "unexpected reason", {planner});

            assert.eq("EXCHANGE", planner.parallelPlan.stage, "unexpected root stage", {planner});
            assert.eq("gather", planner.parallelPlan.routing, "unexpected routing", {planner});
            assert.eq(false, planner.parallelPlan.sortPreserving, "unexpected order", {planner});
            assert.docEq(
                {type: "unpartitioned"},
                planner.parallelPlan.distribution,
                "unexpected distribution",
            );
            assert.docEq(
                {type: "roundRobin"},
                planner.parallelPlan.inputStage.distribution,
                "unexpected input distribution",
            );
            assert.eq("COLLSCAN", planner.parallelPlan.inputStage.stage, "unexpected input", {
                planner,
            });

            // The results must not depend on the plan. Order is ignored since a parallel plan does
            // not preserve it.
            const sortById = (docs) => [...docs].sort((l, r) => l._id - r._id);
            const results = sortById(exhaustCursor(db, kFindCmd));
            setParams({internalQueryEnableParallelQuery: false});
            assert.eq(sortById(exhaustCursor(db, kFindCmd)), results, "results depend on the plan");
        });
    });

    describe("when the query has a projection", function () {
        const projectionCmd = {...kFindCmd, projection: {a: 1, _id: 0}};

        it("runs the projection on the workers below the gather", function () {
            const planner = explainParallelPlanner(db, projectionCmd);
            assert.eq("parallel", planner?.decision, "expected a parallel plan", {planner});

            const gather = planner.parallelPlan;
            assert.eq("EXCHANGE", gather.stage, "unexpected root stage", {planner});
            assert.eq("gather", gather.routing, "unexpected routing", {planner});
            assert.eq("PROJECTION_SIMPLE", gather.inputStage.stage, "unexpected input", {planner});
            assert.docEq(
                {type: "roundRobin"},
                gather.inputStage.distribution,
                "unexpected projection distribution",
            );
        });

        it("returns the same results as the serial plan", function () {
            const sortByA = (docs) => [...docs].sort((l, r) => l.a - r.a);
            const results = sortByA(exhaustCursor(db, projectionCmd));
            assert.eq(kNumDocs, results.length);
            assert.docEq(
                sortByA(kDocs.map((doc) => ({a: doc.a}))),
                results,
                "unexpected projected results",
            );
        });
    });

    describe("when the collection is clustered", function () {
        const clusteredName = "clustered";

        before(function () {
            assert.commandWorked(
                db.createCollection(clusteredName, {clusteredIndex: {key: {_id: 1}, unique: true}}),
            );
            assert.commandWorked(db[clusteredName].insert(kDocs));
        });

        after(function () {
            assert(db[clusteredName].drop());
        });

        it("reports a clustered collection scan", function () {
            assertSerialPlan(db, {find: clusteredName, filter: kFilter}, "unsupportedNode");
        });

        it("reports a bounded-range scan of a clustered collection", function () {
            const cmd = {find: clusteredName, filter: {_id: {$gte: 3, $lt: 7}}};
            assertSerialPlan(db, cmd, "unsupportedNode");
            assert.eq(4, exhaustCursor(db, cmd).length);
        });
    });
});

describe("gating of parallel collection scans on a replica set", function () {
    let rst;
    let db;

    before(function () {
        rst = new ReplSetTest({
            nodes: 1,
            nodeOptions: {setParameter: {...kParallelParams}},
        });
        rst.startSet();
        rst.initiate();
        db = rst.getPrimary().getDB(jsTestName());
        assert.commandWorked(db[kCollName].insert(kDocs));
    });

    after(function () {
        rst.stopSet();
    });

    function assertSerialWithAllowedIndexes(allowedIndexes, reason) {
        const qsutils = new QuerySettingsUtils(db, kCollName);
        const query = qsutils.makeFindQueryInstance({filter: kFilter});
        const settings = {indexHints: {ns: {db: db.getName(), coll: kCollName}, allowedIndexes}};
        qsutils.withQuerySettings(query, settings, () => {
            assertSerialPlan(db, kFindCmd, reason);
        });
    }

    it("reports a forward $natural index hint set through query settings", function () {
        assertSerialWithAllowedIndexes([{$natural: 1}], "requestedNaturalOrder");
    });

    it("reports a backward $natural index hint set through query settings", function () {
        assertSerialWithAllowedIndexes([{$natural: -1}], "requestedNaturalOrder");
    });

    it("reports both $natural directions allowed through query settings", function () {
        assertSerialWithAllowedIndexes([{$natural: 1}, {$natural: -1}], "requestedNaturalOrder");
    });

    it("reports linearizable read concern", function () {
        const explain = assert.commandWorked(
            db.runCommand({
                explain: kFindCmd,
                verbosity: "queryPlanner",
                readConcern: {level: "linearizable"},
            }),
        );
        assert.docEq(
            {decision: "serial", reason: "linearizableReadConcern"},
            getQueryPlanners(explain)[0].parallelPlanner,
            "unexpected parallelPlanner",
            {explain},
        );
        const cmd = {...kFindCmd, readConcern: {level: "linearizable"}};
        assert.eq(kNumDocs, exhaustCursor(db, cmd).length);
    });

    it("never parallelizes an oplog scan", function () {
        const local = db.getSiblingDB("local");
        const cmd = {find: "oplog.rs", filter: {ts: {$gte: Timestamp(0, 1)}}};
        // An oplog scan never reaches the SBE lowering path, so the parallel planner has no
        // decision to report.
        assert.eq(
            undefined,
            explainParallelPlanner(local, cmd),
            "expected no parallelPlanner section for an oplog scan",
            {cmd},
        );
        assert.gt(exhaustCursor(local, cmd).length, 0);
    });
});
