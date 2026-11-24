/**
 * Tests that container insert, update, and delete operations on integer and string keyed containers
 * appear on disk.
 *
 * @tags: [requires_replication, requires_wiredtiger, featureFlagPrimaryDrivenIndexBuilds]
 */
import {
    createWtTable,
    dumpWtTable,
    wtExtractRecordsFromDump,
} from "jstests/disk/libs/wt_file_helper.js";
import {FeatureFlagUtil} from "jstests/libs/feature_flag_util.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";

const SIGTERM = 15;

const rst = new ReplSetTest({nodes: 1});
rst.startSet();
rst.initiate();

let primary = rst.getPrimary();
const primaryDB = primary.getDB(jsTestName());
const dbpath = rst.getDbPath(primary);

if (!FeatureFlagUtil.isPresentAndEnabled(primaryDB, "ContainerWrites")) {
    rst.stopSet();
    quit();
}

function makeOp(op, ns, uri, o) {
    return {op, ns, container: uri, o};
}

const ci = (ns, uri, k, v) => makeOp("ci", ns, uri, v !== undefined ? {k, v} : {k});
const cu = (ns, uri, k, v) => makeOp("cu", ns, uri, {k, v, "$v": NumberLong(1)});
const cd = (ns, uri, k) => makeOp("cd", ns, uri, {k});

function restartAndGetDB(dbName) {
    rst.stopSet(SIGTERM, /*forRestart*/ true);
    rst.startSet({}, /*restart*/ true);
    return rst.getPrimary().getDB(dbName);
}

function runApplyOps(db, ops) {
    assert.commandWorked(db.runCommand({applyOps: ops}));
}

function toDict(arr) {
    assert.eq(0, arr.length % 2);
    const out = {};
    for (let i = 0; i < arr.length; i += 2) {
        out[arr[i]] = arr[i + 1];
    }
    return out;
}

// Reserved NamespaceString used for container ops.
const ns = "admin.$container";
const binA = BinData(0, "QQ==");
const binB = BinData(0, "Qg==");
const binC = BinData(0, "Qw==");
const binD = BinData(0, "RA==");
const binEmpty = BinData(0, "");

const cases = [
    {
        uri: "index-intkeys",
        cfg: "key_format=q,value_format=u",
        ops: [
            (uri) => ci(ns, uri, NumberLong(1), binA),
            (uri) => ci(ns, uri, NumberLong(2), binB),
            (uri) => cd(ns, uri, NumberLong(1)),
        ],
        expected: {
            2: "B",
        },
    },
    {
        uri: "index-multiintkeys",
        cfg: "key_format=q,value_format=u",
        ops: [
            (uri) => ci(ns, uri, [NumberLong(1), NumberLong(2)], binA),
            (uri) => ci(ns, uri, [NumberLong(3), NumberLong(4)]),
            (uri) => ci(ns, uri, [NumberLong(5), NumberLong(6)], [binB, binC]),
            (uri) => cd(ns, uri, [NumberLong(1), NumberLong(4)]),
        ],
        expected: {
            2: "A",
            3: "",
            5: "B",
            6: "C",
        },
    },
    {
        uri: "index-stringkeys",
        cfg: "key_format=u,value_format=u",
        ops: [
            (uri) => ci(ns, uri, binA, binA),
            (uri) => ci(ns, uri, binB, binB),
            (uri) => cd(ns, uri, binA),
        ],
        expected: {
            "B": "B",
        },
    },
    {
        uri: "index-multistringkeys",
        cfg: "key_format=u,value_format=u",
        ops: [
            (uri) => ci(ns, uri, [binA, binB, binC]),
            (uri) => ci(ns, uri, binD, binEmpty),
            (uri) => cd(ns, uri, [binC, binD]),
        ],
        expected: {
            "A": "",
            "B": "",
        },
    },
    {
        uri: "index-multistringkeysvalues",
        cfg: "key_format=u,value_format=u",
        ops: [
            (uri) => ci(ns, uri, [binA, binB], binA),
            (uri) => ci(ns, uri, [binC, binD], [binC, binD]),
        ],
        expected: {
            "A": "A",
            "B": "A",
            "C": "C",
            "D": "D",
        },
    },
    {
        uri: "index-intkeymultistringvalues",
        cfg: "key_format=q,value_format=u",
        ops: [
            (uri) => ci(ns, uri, NumberLong(122), [binA, binB, binB]),
            (uri) => cu(ns, uri, NumberLong(123), binA),
            (uri) => ci(ns, uri, NumberLong(125), [binC, binD]),
            (uri) => cd(ns, uri, NumberLong(122)),
        ],
        expected: {
            123: "A",
            124: "B",
            125: "C",
            126: "D",
        },
    },
    {
        uri: "index-intkeys-update",
        cfg: "key_format=q,value_format=u",
        ops: [
            (uri) => ci(ns, uri, NumberLong(1), binA),
            (uri) => ci(ns, uri, NumberLong(2), binB),
            (uri) => cu(ns, uri, NumberLong(1), binC),
        ],
        expected: {
            1: "C",
            2: "B",
        },
    },
    {
        uri: "index-stringkeys-update",
        cfg: "key_format=u,value_format=u",
        ops: [
            (uri) => ci(ns, uri, binA, binA),
            (uri) => ci(ns, uri, binB, binB),
            (uri) => cu(ns, uri, binA, binC),
        ],
        expected: {
            "A": "C",
            "B": "B",
        },
    },
    {
        uri: "index-stringkeys-multiupdate",
        cfg: "key_format=u,value_format=u",
        ops: [
            (uri) => ci(ns, uri, [binA, binB, binC, binD], binA),
            (uri) => cu(ns, uri, [binB, binC], binC),
            (uri) => cu(ns, uri, [binB, binD], [binB, binD]),
        ],
        expected: {
            "A": "A",
            "B": "B",
            "C": "C",
            "D": "D",
        },
    },
];

for (const t of cases) {
    rst.stopSet(SIGTERM, /*forRestart*/ true);
    createWtTable(dbpath, t.uri, t.cfg);

    let db = restartAndGetDB(primaryDB.getName());
    runApplyOps(
        db,
        t.ops.map((f) => f(t.uri)),
    );

    rst.stopSet(SIGTERM, /*forRestart*/ true);
    const lines = dumpWtTable(t.uri, dbpath, "pretty");
    const datalines = wtExtractRecordsFromDump(lines);
    assert.docEq(t.expected, toDict(datalines));
}

rst.stopSet();
