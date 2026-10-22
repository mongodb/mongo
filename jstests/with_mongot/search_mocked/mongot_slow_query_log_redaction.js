/**
 * Verify that the mongot metadata in the slow query log ('attr.mongot') honors
 * 'redactClientLogData', and that the mongot-provided 'slowQueryLog' is still logged as-is when
 * redaction is off.
 */
import {after, afterEach, before, describe, it} from "jstests/libs/mochalite.js";
import {getUUIDFromListCollections} from "jstests/libs/uuid_util.js";
import {mongotCommandForQuery, MongotMock} from "jstests/with_mongot/mongotmock/lib/mongotmock.js";

const kPayload = "mongotSlowQueryLogPayloadValue";
const kSlowQueryLogId = 51803;
const searchQuery = {query: "cakes", path: "title"};
const cursorId = NumberLong(17);

describe("mongot metadata in the slow query log", function () {
    let mongotmock;
    let mongotConn;
    let conn;
    let testDB;
    let coll;
    let collUUID;

    before(function () {
        mongotmock = new MongotMock();
        mongotmock.start();
        mongotConn = mongotmock.getConnection();

        conn = MongoRunner.runMongod({setParameter: {mongotHost: mongotConn.host}});
        testDB = conn.getDB(jsTestName());
        coll = testDB.coll;
        assert.commandWorked(coll.insert({_id: 1, title: "cakes"}));
        assert.commandWorked(coll.insert({_id: 2, title: "cookies and cakes"}));
        collUUID = getUUIDFromListCollections(testDB, coll.getName());

        assert.commandWorked(testDB.runCommand({profile: 0, slowms: -1}));
    });

    after(function () {
        assert.commandWorked(testDB.runCommand({profile: 0, slowms: 200}));
        MongoRunner.stopMongod(conn);
        mongotmock.stop();
    });

    function runSearchAndGetSlowQueryLog() {
        const history = [
            {
                expectedCommand: mongotCommandForQuery({
                    query: searchQuery,
                    collName: coll.getName(),
                    db: testDB.getName(),
                    collectionUUID: collUUID,
                }),
                response: {
                    ok: 1,
                    cursor: {
                        id: NumberLong(0),
                        ns: coll.getFullName(),
                        nextBatch: [
                            {_id: 2, $searchScore: 0.654},
                            {_id: 1, $searchScore: 0.321},
                        ],
                    },
                    vars: {
                        SEARCH_META: {
                            value: 42,
                            count: {lowerBound: 2},
                            slowQueryLog: {msg: kPayload},
                        },
                    },
                },
            },
        ];
        assert.commandWorked(mongotConn.adminCommand({setMockResponses: 1, cursorId, history}));
        assert.commandWorked(testDB.adminCommand({clearLog: "global"}));

        assert.eq(coll.aggregate([{$search: searchQuery}]).toArray().length, 2);

        const lines = assert.commandWorked(testDB.adminCommand({getLog: "global"})).log;
        const mongotAttrs = lines
            .map((line) => JSON.parse(line))
            .filter((entry) => entry.id === kSlowQueryLogId && entry.attr.mongot !== undefined)
            .map((entry) => entry.attr.mongot);
        assert.gt(mongotAttrs.length, 0, "no slow query log line with mongot metadata", {lines});
        return {lines, mongotAttrs};
    }

    function assertAllLeafValuesRedacted(obj) {
        for (const [field, value] of Object.entries(obj)) {
            if (value !== null && typeof value === "object") {
                assertAllLeafValuesRedacted(value);
            } else {
                assert(value === "###" || value === null, "value is not redacted", {field, obj});
            }
        }
    }

    it("logs the mongot metadata as-is when redaction is off", function () {
        const {mongotAttrs} = runSearchAndGetSlowQueryLog();
        assert(
            mongotAttrs.some((m) => m.slowQueryLog && m.slowQueryLog.msg === kPayload),
            "expected mongot slowQueryLog in slow query log",
            {mongotAttrs},
        );
    });

    describe("with redactClientLogData", function () {
        // 'redactClientLogData' is only available in enterprise builds.
        if (!getBuildInfo().modules.includes("enterprise")) {
            jsTest.log.info("Skipping redaction test: 'redactClientLogData' requires enterprise");
            return;
        }

        afterEach(function () {
            assert.commandWorked(
                testDB.adminCommand({setParameter: 1, redactClientLogData: false}),
            );
        });

        it("masks every mongot metadata value", function () {
            assert.commandWorked(testDB.adminCommand({setParameter: 1, redactClientLogData: true}));
            const {lines, mongotAttrs} = runSearchAndGetSlowQueryLog();
            for (const line of lines) {
                assert(!line.includes(kPayload), "found unredacted mongot metadata in log", {line});
            }
            for (const mongot of mongotAttrs) {
                assert(mongot.hasOwnProperty("cursorid"), "missing cursorid", {mongot});
                assert(mongot.hasOwnProperty("slowQueryLog"), "missing slowQueryLog", {mongot});
                assert(mongot.slowQueryLog.hasOwnProperty("msg"), "missing slowQueryLog.msg", {
                    mongot,
                });
                assertAllLeafValuesRedacted(mongot);
            }
        });
    });
});
