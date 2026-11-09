/**
 * Defines the tests of the per-document limit on the size of generated index keys,
 * 'indexMaxSizeGeneratedKeysPerDocumentKB', for one index type.
 *
 * Some index types re-encode a large field of a document in every key that they generate for the
 * document. For example, a compound index over a large scalar and an array re-encodes the scalar in
 * every key generated for the array. A single legal document can therefore generate a very large
 * key set. The limit must:
 *   - fail an index build over such a document with CannotBuildIndexKeys, on every node,
 *   - fail inserts and updates that would exceed it,
 *   - not apply when it is set to zero,
 *   - not apply when removing keys, so documents that exceeded the limit before it was lowered can
 *     still be updated or deleted without leaving dangling index entries,
 *   - not apply to validate, so documents that exceeded the limit before it was lowered do not
 *     cause validate to report errors.
 */
import {IndexBuildTest} from "jstests/noPassthrough/libs/index_build.js";

const limitKB = 16384;         // 16 MiB.
const bigBytes = 1024 * 1024;  // Each generated key re-encodes a 1 MiB scalar.
const overLimitNumKeys = 20;   // About 20 MiB of keys, which exceeds the limit.
const underLimitNumKeys = 8;   // About 8 MiB of keys, which is within the limit.
const indexName = "key_bytes_idx";

// A scalar that every generated key re-encodes.
export const bigScalar = "x".repeat(bigBytes);

// Returns [0, 1, ..., length - 1].
export const range = (length) => Array.from({length: length}, (_, i) => i);

/**
 * Defines the tests for one index type.
 *
 * @param {string} indexType A name for the index type, used in the name of the tests.
 * @param {Object} indexSpec The key pattern of the index.
 * @param {function(number): Object} makeFields Returns the fields of a document that generates
 *     'numKeys' keys of about 1 MiB each for the index. Also used as the argument of $set to turn
 *     a document into one that generates 'numKeys' keys.
 * @param {Object} normalFields The fields of a document that generates a small number of small
 *     keys.
 */
export function indexKeyByteLimitTest({indexType, indexSpec, makeFields, normalFields}) {
    jsTestLog(`indexKeyByteLimitTest (${indexType})`);
    let rst;
    let primary;
    let secondary;
    let coll;
    let secondaryColl;

    function setLimitKB(kb) {
        for (const node of rst.nodes) {
            assert.commandWorked(
                node.adminCommand({
                    setParameter: 1,
                    indexMaxSizeGeneratedKeysPerDocumentKB: kb,
                }),
            );
        }
    }

    function assertIndexesOnAllNodes(numIndexes, readyIndexes) {
        IndexBuildTest.assertIndexesSoon(coll, numIndexes, readyIndexes, []);
        IndexBuildTest.assertIndexesSoon(secondaryColl, numIndexes, readyIndexes, []);
    }

    // Asserts that the index build committed and that the index is ready on all nodes.
    function assertIndexCommittedOnAllNodes() {
        rst.awaitReplication();
        for (const c of [coll, secondaryColl]) {
            IndexBuildTest.assertIndexesSoon(c, 2, ["_id_", indexName]);
        }
    }

    // Validate can warn that it could not complete on a table that is in use. Those warnings,
    // and the per-table summaries they produce, are transient and unrelated to the key limit.
    function nonTransientWarnings(res) {
        return res.warnings.filter((w) => !w.includes("transient issue") &&
                                       !w.startsWith("Found warnings in"));
    }

    function assertValidatesCleanly(c) {
        const res = assert.commandWorked(c.validate({full: true}));
        assert(res.valid, `Expected validate to report a valid collection ${res}`);
        assert.eq(0, res.errors.length, `Expected validate to report no errors ${res}`);
        assert.eq(0, res.extraIndexEntries.length, `Expected no extra index entries ${res}`);
        assert.eq(0, res.missingIndexEntries.length, `Expected no missing index entries ${res}`);
        assert.eq(
            0, nonTransientWarnings(res).length, `Expected validate to report no warnings ${res}`);
    }

    // Inserts a document that generates 'numKeys' keys of about 1 MiB each for the index.
    function insertDoc(id, numKeys) {
        return coll.insert(Object.assign({_id: id}, makeFields(numKeys)));
    }

    function createIndex() {
        return coll.createIndex(indexSpec, {name: indexName});
    }

    function before() {
        const nodeParams = {indexMaxSizeGeneratedKeysPerDocumentKB: limitKB};
        rst = new ReplSetTest({
            nodes: [
                {setParameter: nodeParams},
                {
                    // Disallow elections on the secondary.
                    rsConfig: {priority: 0},
                    setParameter: nodeParams,
                },
            ],
        });
        rst.startSet();
        rst.initiate();

        primary = rst.getPrimary();
        secondary = rst.getSecondary();
        coll = primary.getDB("test")[jsTestName()];
        secondaryColl = secondary.getDB("test")[jsTestName()];
    };

    function beforeEach() {
        // Use a non-empty collection so that index builds do not take the empty collection
        // path.
        assert.commandWorked(coll.insert(Object.assign({_id: "normal"}, normalFields)));
    };

    function afterEach() {
        // Restore the limit and drop the collection, including any documents that exceed the
        // limit.
        setLimitKB(limitKB);
        assert(coll.drop());
        rst.awaitReplication();
    };

    function after() {
        rst.stopSet();
    };

    const tests = [
        [
            "fails an index build over a document that exceeds the limit on all nodes",
            () => {
                assert.commandWorked(insertDoc("over", overLimitNumKeys));
                rst.awaitReplication();

                const awaitBuild = IndexBuildTest.startIndexBuild(
                    primary,
                    coll.getFullName(),
                    indexSpec,
                    {name: indexName},
                    [ErrorCodes.CannotBuildIndexKeys],
                );
                awaitBuild();
                rst.awaitReplication();
                assertIndexesOnAllNodes(1, ["_id_"]);

                // The primary aborts the build and replicates the abort, so the secondary discards
                // the index it built or was building as well.
                const cmdNs = coll.getDB().getCollection("$cmd").getFullName();
                for (const node of [primary, secondary]) {
                    const ops = rst.dumpOplog(
                        node, {op: "c", ns: cmdNs, "o.abortIndexBuild": coll.getName()});
                    assert.eq(
                        1, ops.length, "Expected abortIndexBuild oplog entry: " + tojson(ops));
                }
            }
        ],
        [
            "builds an index when no document exceeds the limit",
            () => {
                assert.commandWorked(insertDoc("under", underLimitNumKeys));
                assert.commandWorked(createIndex());
                assertIndexCommittedOnAllNodes();
            }
        ],
        [
            "fails inserts and updates that exceed the limit without partial index entries",
            () => {
                assert.commandWorked(createIndex());
                assert.commandWorked(insertDoc("under", underLimitNumKeys));

                assert.commandFailedWithCode(insertDoc("over", overLimitNumKeys),
                                             ErrorCodes.CannotBuildIndexKeys);
                assert.eq(0, coll.countDocuments({_id: "over"}));

                assert.commandFailedWithCode(
                    coll.update({_id: "under"}, {$set: makeFields(overLimitNumKeys)}),
                    ErrorCodes.CannotBuildIndexKeys,
                );
                assert.docEq(Object.assign({_id: "under"}, makeFields(underLimitNumKeys)),
                             coll.findOne({_id: "under"}));

                // Writes within the limit still work.
                assert.commandWorked(insertDoc("under2", underLimitNumKeys));

                rst.awaitReplication();
                assertValidatesCleanly(coll);
                assertValidatesCleanly(secondaryColl);
            }
        ],
        [
            "does not enforce the limit when it is zero",
            () => {
                assert.commandWorked(createIndex());
                setLimitKB(0);
                assert.commandWorked(insertDoc("over", overLimitNumKeys));

                // Building an index over a document that exceeds the limit also succeeds.
                assert.commandWorked(coll.dropIndex(indexName));
                assert.commandWorked(createIndex());
                rst.awaitReplication();
                assertIndexesOnAllNodes(2, ["_id_", indexName]);
            }
        ],
        [
            "can update and remove documents that exceeded the limit before it was restored",
            () => {
                assert.commandWorked(createIndex());

                // These documents simulate documents that were inserted before the limit existed or
                // was lowered.
                setLimitKB(0);
                assert.commandWorked(insertDoc("legacy1", overLimitNumKeys));
                assert.commandWorked(insertDoc("legacy2", overLimitNumKeys));
                rst.awaitReplication();
                setLimitKB(limitKB);

                // New writes that exceed the limit fail.
                assert.commandFailedWithCode(insertDoc("over", overLimitNumKeys),
                                             ErrorCodes.CannotBuildIndexKeys);

                // Removing keys is not limited, so the old keys of a legacy document are removed
                // even though they exceed the limit.
                assert.commandWorked(
                    coll.update({_id: "legacy1"}, {$set: makeFields(underLimitNumKeys)}));
                assert.commandFailedWithCode(
                    coll.update({_id: "legacy1"}, {$set: makeFields(overLimitNumKeys)}),
                    ErrorCodes.CannotBuildIndexKeys,
                );
                assert.commandWorked(coll.deleteOne({_id: "legacy2"}));

                // No index entries remain for the removed or shrunk documents.
                rst.awaitReplication();
                assertValidatesCleanly(coll);
                assertValidatesCleanly(secondaryColl);
            }
        ],
        [
            "does not apply the limit when validating documents that exceed it",
            () => {
                assert.commandWorked(createIndex());

                // These documents simulate documents that were inserted before the limit existed or
                // was lowered.
                setLimitKB(0);
                assert.commandWorked(insertDoc("legacy1", overLimitNumKeys));
                assert.commandWorked(insertDoc("legacy2", overLimitNumKeys));
                rst.awaitReplication();
                setLimitKB(limitKB);

                // Validate regenerates the keys of every document, including those that exceed the
                // limit, and must find an index entry for each of them.
                assertValidatesCleanly(coll);
                assertValidatesCleanly(secondaryColl);
            }
        ],
    ];

    before();
    for (const [name, testFn] of tests) {
        jsTestLog(`${indexType}: ${name}`);
        beforeEach();
        try {
            testFn();
        } finally {
            afterEach();
        }
    }
    after();
}
