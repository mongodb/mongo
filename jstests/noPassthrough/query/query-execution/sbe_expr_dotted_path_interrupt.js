import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {funWithArgs} from "jstests/libs/parallel_shell_helpers.js";
import {getEngine} from "jstests/libs/query/analyze_plan.js";

const numSubdocs = 300000;
const numComparisons = 20;
const filter = {
    $expr: {$or: Array.from({length: numComparisons}, (_, i) => ({$eq: ["$a.b", i]}))},
};

describe("SBE $expr over a dotted path into one large array of subdocuments", function () {
    let conn;
    let db;
    let coll;

    before(function () {
        conn = MongoRunner.runMongod({
            setParameter: {internalQueryFrameworkControl: "trySbeEngine"},
        });
        assert.neq(conn, null, "mongod failed to start");
        db = conn.getDB(jsTestName());
        coll = db.coll;
        assert.commandWorked(
            coll.insertOne({_id: 1, a: Array.from({length: numSubdocs}, () => ({b: 1}))}),
        );
    });

    after(function () {
        if (conn) {
            MongoRunner.stopMongod(conn);
            conn = null;
        }
    });

    it("runs in SBE", function () {
        const explain = coll.find(filter).explain();
        assert.eq(getEngine(explain), "sbe", "expected the query to run in SBE", {explain});
    });

    it("observes maxTimeMS", function () {
        assert.commandFailedWithCode(
            db.runCommand({find: coll.getName(), filter, maxTimeMS: 1}),
            ErrorCodes.MaxTimeMSExpired,
        );
    });

    it("observes killOp", function () {
        const comment = jsTestName() + "-killOp";
        const awaitInterrupted = startParallelShell(
            funWithArgs(
                function (dbName, collName, filter, comment) {
                    const testDB = db.getSiblingDB(dbName);
                    let res;
                    do {
                        res = testDB.runCommand({find: collName, filter, comment});
                    } while (res.ok);
                    assert.commandFailedWithCode(res, ErrorCodes.Interrupted);
                    assert.commandWorked(testDB.interrupted.insertOne({_id: 1}));
                },
                db.getName(),
                coll.getName(),
                filter,
                comment,
            ),
            conn.port,
        );

        assert.soon(() => {
            const ops = db
                .getSiblingDB("admin")
                .aggregate([{$currentOp: {}}, {$match: {"command.comment": comment}}])
                .toArray();
            ops.forEach((op) => assert.commandWorked(db.adminCommand({killOp: 1, op: op.opid})));
            return db.interrupted.countDocuments({}) === 1;
        });
        awaitInterrupted();
    });
});
