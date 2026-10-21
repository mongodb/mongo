/**
 * Tests that a $jsonSchema 'encrypt' keyword with a very long, heavily escaped JSON Pointer
 * 'keyId' parses.
 *
 * @tags: [
 *   requires_non_retryable_commands,
 * ]
 */

const coll = db[jsTestName()];
coll.drop();
assert.commandWorked(coll.insert({a: 1}));

for (const escape of ["~1", "~0"]) {
    const keyId = "/" + escape.repeat(1024 * 1024);
    assert.commandWorked(
        db.runCommand({find: coll.getName(), filter: {$jsonSchema: {encryptMetadata: {keyId}}}}),
    );
    assert.commandWorked(
        db.runCommand({
            find: coll.getName(),
            filter: {$jsonSchema: {properties: {a: {encrypt: {keyId}}}}},
        }),
    );
}
