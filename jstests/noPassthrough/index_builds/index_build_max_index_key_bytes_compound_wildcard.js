/**
 * Tests that the per-document limit on the size of generated index keys,
 * 'indexMaxSizeGeneratedKeysPerDocumentKB', is enforced for compound wildcard indexes. A compound
 * wildcard index generates one key for each leaf covered by the wildcard component, and every key
 * re-encodes the regular fields of the index.
 *
 * @tags: [
 *   requires_replication,
 * ]
 */
import {
    bigScalar,
    indexKeyByteLimitTest,
    range,
} from "jstests/noPassthrough/libs/index_builds/index_key_byte_limit.js";

indexKeyByteLimitTest({
    indexType: "compound wildcard",
    indexSpec: {big: 1, "sub.$**": 1},
    makeFields: (numKeys) => ({
        big: bigScalar,
        sub: Object.fromEntries(range(numKeys).map((i) => ["f" + i, i])),
    }),
    normalFields: {big: "x", sub: {f0: 0}},
});
