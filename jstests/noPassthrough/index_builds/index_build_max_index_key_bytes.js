/**
 * Tests that the per-document limit on the size of generated btree index keys,
 * 'indexMaxSizeGeneratedKeysPerDocumentKB', is enforced when keys are added to an index. A compound
 * index over a large scalar and an array re-encodes the scalar in every key generated for the
 * array.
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
    indexType: "btree",
    indexSpec: {big: 1, arr: 1},
    makeFields: (numKeys) => ({big: bigScalar, arr: range(numKeys)}),
    normalFields: {big: "x", arr: [1]},
});
