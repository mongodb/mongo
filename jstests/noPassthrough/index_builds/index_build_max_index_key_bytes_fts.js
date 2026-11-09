/**
 * Tests that the per-document limit on the size of generated index keys,
 * 'indexMaxSizeGeneratedKeysPerDocumentKB', is enforced for text indexes. A text index generates
 * one key for each unique term, and every key re-encodes the non-text fields of the index.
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
    indexType: "text",
    indexSpec: {big: 1, text: "text"},
    makeFields: (numKeys) => ({
        big: bigScalar,
        text: range(numKeys)
            .map((i) => "term" + i)
            .join(" "),
    }),
    normalFields: {big: "x", text: "term0"},
});
