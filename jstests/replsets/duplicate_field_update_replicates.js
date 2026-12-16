/**
 * A document can be stored with two fields of the same name. Before the fix, a $set of that name
 * updated only the first field on the primary. The oplog entry names the field once. The secondary
 * applied that entry to every field of the same name. The secondary's document then differed from
 * the primary's, and the extra copies made it more likely to cross the 16MB document size limit
 * and crash.
 *
 * This test checks that the primary and the secondary store the same bytes. It covers the three
 * cases exercised by the document diff applier unit tests: a $set of the duplicated name, an
 * $unset of a different field, and an $unset of the duplicated name. Only the first field of a
 * duplicated name is updated or removed. A fourth case repeats one name many times and $sets it
 * to a value large enough that rewriting every copy would exceed the 16MB document limit. Only the
 * first copy changes, so the stored document stays under that limit.
 *
 * JavaScript objects keep one value per name, so the images are field lists. toBson() preserves
 * repeated names. findOne() is queried by _id; bsonBinaryEqual compares the stored bytes.
 */

import {ReplSetTest} from "jstests/libs/replsettest.js";

// Suites such as replica_sets_last_lts set useRandomBinVersionsWithinReplicaSet and assign an
// older binary to a random node. A secondary on that older binary still applies one delta to every
// field of the same name, so its stored bytes differ from the primary. This test checks the new
// secondary behavior. Those suites reject an explicit binVersion, so both nodes cannot be pinned
// to latest here.
if (jsTest.options().useRandomBinVersionsWithinReplicaSet) {
    jsTest.log.info(
        "Skipping duplicate-field replication test; an older secondary still rewrites every copy of the field",
    );
    quit();
}

function hexByte(n) {
    return (n & 0xff).toString(16).padStart(2, "0");
}

function int32Hex(n) {
    return hexByte(n) + hexByte(n >> 8) + hexByte(n >> 16) + hexByte(n >> 24);
}

function cstringHex(s) {
    return Array.from(s, (c) => hexByte(c.charCodeAt(0))).join("") + "00";
}

// We cannot define a BSON object with duplicate field names directly in JavaScript: an object keeps
// one value per name, so {a: 1, a: 2} is just {a: 2} by the time it is sent. Instead, we build the
// BSON bytes for the field list by hand and turn them into a BSON object with hexToBSON(). The
// result is a real BSON object with both copies of the repeated name, which insert() sends as is.
// Numbers are BSON int32. Strings are BSON strings. Field order is kept, including repeated names.
function toBson(fields) {
    const body =
        fields
            .map(([name, value]) => {
                const nameHex = cstringHex(name);
                if (typeof value === "number") {
                    return "10" + nameHex + int32Hex(value);
                }
                const bytes = cstringHex(value);
                return "02" + nameHex + int32Hex(bytes.length / 2) + bytes;
            })
            .join("") + "00";
    return hexToBSON(int32Hex(body.length / 2 + 4) + body);
}

// Byte size of one field encoded the same way as toBson(). Numbers are int32. Strings include the
// trailing NUL in their length prefix.
function bsonElementSize(name, value) {
    const header = 1 + name.length + 1;
    if (typeof value === "number") {
        return header + 4;
    }
    return header + 4 + value.length + 1;
}

// Byte size of a field list encoded the same way as toBson(), including the length prefix and EOO.
function bsonDocumentSize(fields) {
    let size = 5;
    for (const [name, value] of fields) {
        size += bsonElementSize(name, value);
    }
    return size;
}

// Start the replica set once. Each case inserts its own document.
function setupReplicaSet() {
    const rst = new ReplSetTest({nodes: 2});
    rst.startSet();
    rst.initiate();

    const primary = rst.getPrimary();
    const secondary = rst.getSecondary();
    return {
        rst,
        primary,
        primaryColl: primary.getDB("test").coll,
        secondaryColl: secondary.getDB("test").coll,
    };
}

// Insert 'preImageFields', or {_id, a: 1, a: 2, b: 3} when that list is omitted. Apply 'update' on
// the primary, and wait until the secondary has applied it. The returned documents are the raw
// BSON from findOne({_id}).
function replicateDuplicateFieldUpdate(
    {primary, primaryColl, secondaryColl, rst},
    id,
    update,
    preImageFields,
) {
    assert.commandWorked(
        primaryColl.insert(
            toBson(
                preImageFields || [
                    ["_id", id],
                    ["a", 1],
                    ["a", 2],
                    ["b", 3],
                ],
            ),
        ),
    );
    rst.awaitReplication();

    assert.commandWorked(primaryColl.update({_id: id}, update));
    rst.awaitReplication();

    return {
        primaryDoc: primaryColl.findOne({_id: id}),
        secondaryDoc: secondaryColl.findOne({_id: id}),
        oplogEntry: primary
            .getDB("local")
            .oplog.rs.find({op: "u", ns: primaryColl.getFullName(), "o2._id": id})
            .sort({$natural: -1})
            .limit(1)
            .next(),
    };
}

// Property access cannot see the second "a", so both nodes are compared as BSON bytes against the
// expected field list. The oplog entry must be a $v:2 delta, which is what the secondary applies.
function assertSameBytes(primaryDoc, secondaryDoc, expectedFields, oplogEntry) {
    const expected = toBson(expectedFields);
    assert(bsonBinaryEqual(primaryDoc, expected), "primary stored an unexpected document");
    assert(
        bsonBinaryEqual(primaryDoc, secondaryDoc),
        "secondary document differs from the primary",
    );
    assert.eq(oplogEntry.o.$v, 2, oplogEntry);
}

// $set of "a" rewrites the first "a" and leaves the second. The delta names "a" once.
function testSetUpdatesFirstDuplicateOnly(ctx) {
    const {primaryDoc, secondaryDoc, oplogEntry} = replicateDuplicateFieldUpdate(
        ctx, // Replica set handles and test collections
        1, // Document _id for this test case
        {$set: {a: "longer"}}, // Update modifier targeting the duplicated field "a"
    );
    assertSameBytes(
        primaryDoc,
        secondaryDoc,
        [
            ["_id", 1],
            ["a", "longer"],
            ["a", 2],
            ["b", 3],
        ],
        oplogEntry,
    );
    assert.eq(oplogEntry.o.diff.u.a, "longer", oplogEntry);
}

// $unset of "b" removes the unique field and leaves both copies of "a".
function testUnsetUniqueFieldLeavesDuplicates(ctx) {
    const {primaryDoc, secondaryDoc, oplogEntry} = replicateDuplicateFieldUpdate(
        ctx, // Replica set handles and test collections
        2, // Document _id for this test case
        {$unset: {b: ""}}, // Update modifier removing unique field "b"
    );
    assertSameBytes(
        primaryDoc,
        secondaryDoc,
        [
            ["_id", 2],
            ["a", 1],
            ["a", 2],
        ],
        oplogEntry,
    );
    assert.eq(oplogEntry.o.diff.d.b, false, oplogEntry);
}

// $unset of "a" removes the first "a" and leaves the second. The oplog calculator cannot build this
// diff from the pre-image and post-image, because that would record both an update of "a" and a
// delete of "a". $unset logs the delete directly.
function testUnsetRemovesFirstDuplicateOnly(ctx) {
    const {primaryDoc, secondaryDoc, oplogEntry} = replicateDuplicateFieldUpdate(
        ctx, // Replica set handles and test collections
        3, // Document _id for this test case
        {$unset: {a: ""}}, // Update modifier removing the first occurrence of duplicate field "a"
    );
    assertSameBytes(
        primaryDoc,
        secondaryDoc,
        [
            ["_id", 3],
            ["a", 2],
            ["b", 3],
        ],
        oplogEntry,
    );
    assert.eq(oplogEntry.o.diff.d.a, false, oplogEntry);
}

// BSONObjMaxUserSize is 16MiB. BSONObjMaxInternalSize is 16KiB past that. Constructing a document
// larger than the internal limit throws BSONObjectTooLarge, which the oplog applier treats as
// fatal. Before the fix, the secondary wrote this $set into every "a". That built a document past
// the internal limit. The fixed applier writes it into the first "a" only.
function testLargeSetStaysUnderDocumentSizeLimit(ctx) {
    const maxBsonUserSize = 16 * 1024 * 1024;
    const maxBsonInternalSize = maxBsonUserSize + 16 * 1024;
    // 2000 copies of "a", and a 10,000-byte new value. One copy of that value plus the remaining
    // ints is a few dozen kilobytes. Writing the value into every copy is about 20MB, past the
    // internal limit. That all-copies document is not built here, because constructing it would throw.
    const copies = 2000;
    const id = 4;
    const largeValue = "x".repeat(10000);

    const preImage = [["_id", id]];
    for (let i = 0; i < copies; i++) {
        preImage.push(["a", 1]);
    }
    preImage.push(["b", 3]);

    const {primaryDoc, secondaryDoc, oplogEntry} = replicateDuplicateFieldUpdate(
        ctx, // Replica set handles and test collections
        id, // Document _id for this test case
        {$set: {a: largeValue}}, // Update modifier targeting the duplicated field "a"
        preImage, // 2000 int fields named "a", plus _id and "b"
    );

    const postImageFirstCopyOnly = [
        ["_id", id],
        ["a", largeValue],
    ];
    for (let i = 1; i < copies; i++) {
        postImageFirstCopyOnly.push(["a", 1]);
    }
    postImageFirstCopyOnly.push(["b", 3]);

    assertSameBytes(primaryDoc, secondaryDoc, postImageFirstCopyOnly, oplogEntry);
    assert.eq(oplogEntry.o.diff.u.a, largeValue, "oplog delta does not carry the new value once");

    // The size formula has to match the bytes just compared. The counterfactual below uses it to
    // add the growth of each copy that the old applier would have rewritten.
    const postImageSize = Object.bsonsize(primaryDoc);
    const estimatedPostImageSize = bsonDocumentSize(postImageFirstCopyOnly);
    assert.eq(
        postImageSize,
        estimatedPostImageSize,
        "post-image size does not match the BSON layout",
        {
            postImageSize,
            estimatedPostImageSize,
        },
    );

    const growthPerExtraCopy = bsonElementSize("a", largeValue) - bsonElementSize("a", 1);
    const sizeIfEveryCopyUpdated = postImageSize + (copies - 1) * growthPerExtraCopy;
    assert.lte(postImageSize, maxBsonUserSize, "stored document crosses the 16MB limit", {
        postImageSize,
        maxBsonUserSize,
    });
    assert.gt(
        sizeIfEveryCopyUpdated,
        maxBsonInternalSize,
        "updating every copy would not have crossed the internal BSON limit",
        {sizeIfEveryCopyUpdated, maxBsonInternalSize},
    );
}

const ctx = setupReplicaSet();
testSetUpdatesFirstDuplicateOnly(ctx);
testUnsetUniqueFieldLeavesDuplicates(ctx);
testUnsetRemovesFirstDuplicateOnly(ctx);
testLargeSetStaysUnderDocumentSizeLimit(ctx);
ctx.rst.stopSet();
