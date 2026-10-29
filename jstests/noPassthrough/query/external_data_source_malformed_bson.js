/**
 * Regression tests for BSON that an external data source may supply but that must be rejected at the
 * ingestion boundary, not passed to the query engine where havoc would result:
 *   1. A crafted document whose top-level size is valid but which contains a nested array element
 *      with a negative embedded size (-4 / 0xFFFFFFFC).
 *   2. A well-formed document larger than BSONObjMaxUserSize, a size invariant that the rest of the
 *      server relies on. Covered both on its own and in the sequence that lands it in an
 *      already-grown read buffer, along with the boundary case that must still be accepted.
 *
 * @tags: [
 *   requires_external_data_source,
 * ]
 */
import {extractUUIDFromObject} from "jstests/libs/uuid_util.js";

const kUrlProtocolFile = "file://";

// Fixture file: a single 12-byte BSON document with a valid top-level size but an embedded array
// element "a" whose nested size is -4.
const kMalformedBsonFixture =
    "jstests/noPassthrough/query/external_data_source_malformed_bson_fixture.bson";

// Kept small to pin the boundary exactly; a larger overshoot only makes the fixture bigger.
const kOvershoot = 25;

// Bytes only reach a file from the shell by way of a JS string, and writeFile() UTF-8 encodes
// anything at or above this (0xFF becomes 0xC3 0xBF), corrupting the document. Every int32 below --
// document sizes and field lengths -- must therefore consist of bytes under this threshold, which is
// why the payloads are split across several fields rather than using one large string.
const kUtf8EncodeThreshold = 0x80;
const kMaxLowByte = kUtf8EncodeThreshold - 1;

// The largest field length whose four little-endian bytes all stay under the threshold.
const kMaxLowByteStrLen = (kMaxLowByte << 16) | (kMaxLowByte << 8) | kMaxLowByte;

// A trailing field whose length brings each document's total size to a value that is itself made of
// bytes under the threshold.
const kFillerStrLen = (1 << 16) | (1 << 8) | 1;

// Any small length; this document only has to be consumed off the front of a block read.
const kSmallStrLen = 16;

// Returns 'n' as a 4-byte little-endian string, asserting it survives the trip unchanged.
function int32LE(n) {
    const bytes = [n & 0xff, (n >>> 8) & 0xff, (n >>> 16) & 0xff, (n >>> 24) & 0xff];
    for (const b of bytes) {
        assert.lt(b,
                  kUtf8EncodeThreshold,
                  "int32 contains a byte that writeFile() would UTF-8 encode and corrupt",
                  {value: n, byte: b});
    }
    return String.fromCharCode(bytes[0], bytes[1], bytes[2], bytes[3]);
}

// Builds a well-formed BSON document holding one string field per entry of 'strLens', laid out by
// hand because a normal BSON builder cannot produce sizes above BSONObjMaxUserSize:
//   int32 totalSize | (0x02 | key | 0x00 | int32 strLen | strLen bytes)... | 0x00
// Each 'strLen' includes the string's NUL terminator.
function makeRawStringBson(strLens) {
    let body = "";
    for (let i = 0; i < strLens.length; ++i) {
        const strLen = strLens[i];
        assert.gt(strLen, 0, "string length must leave room for its NUL terminator", {strLen});
        body += "\x02" +                                  // type: string
            String.fromCharCode("a".charCodeAt(0) + i) +  // key: "a", "b", ... (single char)
            "\x00" + int32LE(strLen) + "x".repeat(strLen - 1) + "\x00";
    }
    return int32LE(4 + body.length + 1) + body + "\x00";
}

// Arguments to the shell's file builtins are marshalled through a BSON object, so contents have to
// be written in chunks that stay well under the BSON size limit.
function writeBinaryFileInChunks(path, contents, chunkSize) {
    writeFile(path, contents.substring(0, chunkSize), true /* useBinaryMode */);
    for (let offset = chunkSize; offset < contents.length; offset += chunkSize) {
        appendFile(path, contents.substring(offset, offset + chunkSize), true /* useBinaryMode */);
    }
}

const conn = MongoRunner.runMongod({setParameter: {enableComputeMode: true}});
const db = conn.getDB(jsTestName());

// The size invariant under test, as the server itself reports it (BSONObjMaxUserSize).
const maxBsonObjectSize = assert.commandWorked(db.hello()).maxBsonObjectSize;

// Reading the document at the limit also grows the cursor's buffer to its maximum, which makes its
// block read size maxBsonObjectSize. The field lengths are chosen so that both totals consist of
// bytes under the UTF-8 threshold; the assertions below pin that they add up for the limit this
// server reports, and will fail loudly if that limit ever changes.
const maxSizeDoc = makeRawStringBson([kMaxLowByteStrLen, kMaxLowByteStrLen - kOvershoot, kFillerStrLen]);
const oversizedDoc = makeRawStringBson([kMaxLowByteStrLen, kMaxLowByteStrLen, kFillerStrLen]);
const smallDoc = makeRawStringBson([kSmallStrLen]);

assert.eq(maxSizeDoc.length, maxBsonObjectSize, "document must sit at the limit");
assert.eq(oversizedDoc.length, maxBsonObjectSize + kOvershoot, "document must exceed the limit");

const generatedFixturePaths = [];

// Writes 'docs' to a generated fixture file and starts an async pipe writer for it, returning the
// pipe's name. The writer must start before the aggregate is sent, so that mongod opening the pipe
// for reading unblocks the writer thread (POSIX named pipe semantics).
function startPipeWriterForDocs(docs) {
    const suffix = extractUUIDFromObject(UUID());
    const fixturePath = MongoRunner.dataPath + "external_data_source_bson_" + suffix + ".bson";
    // Generated at runtime rather than committed, as the fixtures run to tens of megabytes.
    writeBinaryFileInChunks(fixturePath, docs.join(""), maxBsonObjectSize / 4);
    generatedFixturePaths.push(fixturePath);

    const pipeName = "external_data_source_bson_" + suffix;
    _writeTestPipeBsonFile(pipeName, docs.length, fixturePath);
    return pipeName;
}

// Runs 'pipeline' over 'pipeName' read as an external data source, returning the results.
function aggregateOverPipe(pipeName, pipeline) {
    return db.coll
        .aggregate(pipeline, {
            $_externalDataSources: [
                {
                    collName: "coll",
                    dataSources:
                        [{url: kUrlProtocolFile + pipeName, storageType: "pipe", fileType: "bson"}],
                },
            ],
        })
        .toArray();
}

function assertAggregateFailsWithCode(pipeName, expectedCode) {
    assert.throwsWithCode(() => aggregateOverPipe(pipeName, [{$project: {a: 1}}]), expectedCode);
}

// Counts server-side to avoid returning the multi-megabyte payloads to the shell.
function assertAggregateReturnsCount(pipeName, expectedCount) {
    assert.eq(aggregateOverPipe(pipeName, [{$count: "n"}]), [{n: expectedCount}]);
}

// 1. A document with a negative embedded element size is rejected by BSON validation.
{
    const pipeName = "external_data_source_malformed_bson_" + extractUUIDFromObject(UUID());
    _writeTestPipeBsonFile(pipeName, 1, kMalformedBsonFixture);

    assertAggregateFailsWithCode(pipeName, 12849400);
}

// 2. A document of exactly BSONObjMaxUserSize is accepted.
assertAggregateReturnsCount(startPipeWriterForDocs([maxSizeDoc]), 1);

// 3. A document larger than BSONObjMaxUserSize is rejected by the explicit size check.
assertAggregateFailsWithCode(startPipeWriterForDocs([oversizedDoc]), 13251201);

// 4. So is an oversized document that fits in an already-grown buffer. This sequence produces that:
//   a. The document at the limit grows the buffer to its maximum, making the block read size
//      BSONObjMaxUserSize.
//   b. The small document is consumed off the front of the next block read, leaving the oversized
//      document near the front of the buffer with most of it buffered.
//   c. Its remainder fits in the buffer's free tail, so it is read without expanding again.
assertAggregateFailsWithCode(startPipeWriterForDocs([maxSizeDoc, smallDoc, oversizedDoc]), 13251201);

while (generatedFixturePaths.length > 0) {
    removeFile(generatedFixturePaths.pop());
}
MongoRunner.stopMongod(conn);
