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
 * duplicated name is updated or removed.
 *
 * JavaScript objects keep one value per name, so the images are field lists. toBson() preserves
 * repeated names. findOne() is queried by _id; bsonBinaryEqual compares the stored bytes.
 *
 * ReplSetTest comes from the shell. This branch's eslint rejects an import of replsettest.js.
 */

// Suites such as replica_sets_last_lts set useRandomBinVersionsWithinReplicaSet and assign an
// older binary to a random node. A secondary on that older binary still applies one delta to every
// field of the same name, so its stored bytes differ from the primary. This test checks the new
// secondary behavior. Those suites reject an explicit binVersion, so both nodes cannot be pinned
// to latest here.
if (jsTest.options().useRandomBinVersionsWithinReplicaSet) {
    jsTest.log(
        "Skipping duplicate-field replication test; an older secondary still rewrites every copy of the field");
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
    const body = fields
                     .map(([name, value]) => {
                         const nameHex = cstringHex(name);
                         if (typeof value === "number") {
                             return "10" + nameHex + int32Hex(value);
                         }
                         const bytes = cstringHex(value);
                         return "02" + nameHex + int32Hex(bytes.length / 2) + bytes;
                     })
                     .join("") +
        "00";
    return hexToBSON(int32Hex(body.length / 2 + 4) + body);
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

// Insert {_id, a: 1, a: 2, b: 3}, apply 'update' on the primary, and wait until the secondary has
// applied it. The returned documents are the raw BSON from findOne({_id}).
function replicateDuplicateFieldUpdate({primary, primaryColl, secondaryColl, rst}, id, update) {
    assert.commandWorked(
        primaryColl.insert(
            toBson([
                ["_id", id],
                ["a", 1],
                ["a", 2],
                ["b", 3],
            ]),
            ),
    );
    rst.awaitReplication();

    assert.commandWorked(primaryColl.update({_id: id}, update));
    rst.awaitReplication();

    return {
        primaryDoc: primaryColl.findOne({_id: id}),
        secondaryDoc: secondaryColl.findOne({_id: id}),
        oplogEntry: primary.getDB("local")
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
    assert(bsonBinaryEqual(primaryDoc, secondaryDoc),
           "secondary document differs from the primary");
    assert.eq(oplogEntry.o.$v, 2, oplogEntry);
}

// $set of "a" rewrites the first "a" and leaves the second. The delta names "a" once.
function testSetUpdatesFirstDuplicateOnly(ctx) {
    const {primaryDoc, secondaryDoc, oplogEntry} = replicateDuplicateFieldUpdate(
        ctx,                    // Replica set handles and test collections
        1,                      // Document _id for this test case
        {$set: {a: "longer"}},  // Update modifier targeting the duplicated field "a"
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
        ctx,                // Replica set handles and test collections
        2,                  // Document _id for this test case
        {$unset: {b: ""}},  // Update modifier removing unique field "b"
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
        ctx,                // Replica set handles and test collections
        3,                  // Document _id for this test case
        {$unset: {a: ""}},  // Update modifier removing the first occurrence of duplicate field "a"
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

const ctx = setupReplicaSet();
testSetUpdatesFirstDuplicateOnly(ctx);
testUnsetUniqueFieldLeavesDuplicates(ctx);
testUnsetRemovesFirstDuplicateOnly(ctx);
ctx.rst.stopSet();
