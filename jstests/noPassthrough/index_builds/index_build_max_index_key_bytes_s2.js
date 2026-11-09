/**
 * Tests that the per-document limit on the size of generated index keys,
 * 'indexMaxSizeGeneratedKeysPerDocumentKB', is enforced for 2dsphere indexes. A compound 2dsphere
 * index takes the cartesian product of the keys of its fields, and every key re-encodes the
 * non-array fields of the index.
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

const point = {type: "Point", coordinates: [0, 0]};

indexKeyByteLimitTest({
    indexType: "2dsphere",
    indexSpec: {loc: "2dsphere", big: 1, arr: 1},
    makeFields: (numKeys) => ({loc: point, big: bigScalar, arr: range(numKeys)}),
    normalFields: {loc: point, big: "x", arr: [1]},
});
