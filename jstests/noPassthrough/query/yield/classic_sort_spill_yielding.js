/**
 * Classic spilling sort releases execution resources during finalization.
 *
 * @tags: [requires_persistence]
 */
import {configureFailPoint} from "jstests/libs/fail_point_util.js";
import {funWithArgs} from "jstests/libs/parallel_shell_helpers.js";
import {after, before, describe, it} from "jstests/libs/mochalite.js";

const numDocs = 10000;
const pipeline = [
    {$match: {modified_date: {$gte: 0}}},
    {$sort: {modified_date: -1}},
    {$facet: {count: [{$count: "n"}]}},
];

describe("classic spilling sort yields resources", function () {
    let conn;
    let db;

    before(function () {
        conn = MongoRunner.runMongod({
            setParameter: {
                internalQueryFrameworkControl: "forceClassicEngine",
                internalQueryExecYieldIterations: 1,
                internalQueryMaxBlockingSortMemoryUsageBytes: 65536,
            },
        });
        assert.neq(conn, null, "mongod failed to start");
        db = conn.getDB(jsTestName());

        const docs = Array.from({length: numDocs}, (_, i) => ({
            _id: i,
            modified_date: i,
            payload: "p".repeat(64),
        }));
        assert.commandWorked(db.history.insertMany(docs));
    });

    after(function () {
        if (conn) {
            MongoRunner.stopMongod(conn);
            conn = null;
        }
    });

    it("releases Global IS during finalization so Global X can be acquired", function () {
        const comment = `${jsTestName()}-global-x`;
        const finalizationFailPoint = configureFailPoint(
            conn,
            "hangBeforeClassicSortFinalization",
            {},
        );
        let yieldFailPoint = null;
        let afterFinalizationFailPoint = null;
        let queryShell = null;
        let sleepShell = null;
        try {
            queryShell = startParallelShell(
                funWithArgs(
                    function (dbName, pipeline, comment) {
                        const result = db
                            .getSiblingDB(dbName)
                            .history.aggregate(pipeline, {allowDiskUse: true, comment})
                            .toArray();
                        assert.eq(result, [{count: [{n: 10000}]}]);
                    },
                    db.getName(),
                    pipeline,
                    comment,
                ),
                conn.port,
            );

            finalizationFailPoint.wait();
            yieldFailPoint = configureFailPoint(conn, "setYieldAllLocksHang", {});
            afterFinalizationFailPoint = configureFailPoint(
                conn,
                "hangAfterClassicSortFinalization",
                {},
            );
            finalizationFailPoint.off();
            yieldFailPoint.wait();

            sleepShell = startParallelShell(
                'assert.commandWorked(db.adminCommand({sleep: 1, lock: "w", seconds: 2}));',
                conn.port,
            );

            // The sleep command must acquire Global X while the sort remains paused in its yield.
            assert.soon(() => {
                const currentOp = db.getSiblingDB("admin").currentOp();
                return currentOp.inprog.some(
                    (op) => op.command && op.command.sleep && op.locks && op.locks.Global === "W",
                );
            }, "Global X was not acquired while classic sort was yielded");

            const queryOps = db.getSiblingDB("admin").currentOp({
                "command.comment": comment,
                active: true,
            });
            assert.eq(queryOps.inprog.length, 1, {queryOps});
            const afterFinalizationState = assert.commandWorked(
                db.adminCommand({
                    getParameter: 1,
                    "failpoint.hangAfterClassicSortFinalization": 1,
                }),
            )["failpoint.hangAfterClassicSortFinalization"];
            assert.eq(
                afterFinalizationState.timesEntered,
                0,
                "finalization completed before the internal sort yield",
            );

            yieldFailPoint.off();
            yieldFailPoint = null;
            afterFinalizationFailPoint.off();
            afterFinalizationFailPoint = null;
            sleepShell();
            sleepShell = null;
            queryShell();
            queryShell = null;
        } finally {
            finalizationFailPoint.off();
            if (afterFinalizationFailPoint) {
                afterFinalizationFailPoint.off();
            }
            if (yieldFailPoint) {
                yieldFailPoint.off();
            }
            if (sleepShell) {
                sleepShell({checkExitSuccess: false});
            }
            if (queryShell) {
                queryShell({checkExitSuccess: false});
            }
        }
    });
});
