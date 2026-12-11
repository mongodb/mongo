/**
 * Tests that the per-document limit on the size of generated index keys,
 * 'indexMaxSizeGeneratedKeysPerDocumentKB', is enforced for 2d indexes. A 2d index generates one
 * key for each location in a location array, and every key re-encodes the trailing fields of the
 * index.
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
    indexType: "2d",
    indexSpec: {loc: "2d", big: 1},
    makeFields: (numKeys) => ({loc: range(numKeys).map((i) => [i, i]), big: bigScalar}),
    normalFields: {loc: [[0, 0]], big: "x"},
});
