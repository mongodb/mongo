/**
 * Tests conversions of JavaScript types implemented by the mozjs engine, run both in the shell and
 * on the server via $where.
 *
 * @tags: [
 *   requires_scripting,
 *   # The $where commands fail by design, which aborts the passthrough's transaction and rolls back
 *   # the document the predicates run against.
 *   does_not_support_transactions,
 *   # Burning this test in on the multiversion sharded passthroughs makes the {A,UB}SAN hosts stop
 *   # responding.
 *   incompatible_aubsan,
 * ]
 */
import {before, describe, it} from "jstests/libs/mochalite.js";

const coll = db[jsTestName()];

// Runs 'fnSource' in the shell and on the server via $where, applying 'check' to each outcome.
function runInShellAndServer(fnSource, check) {
    check(() => eval(`(${fnSource})()`), "shell");
    check(() => coll.find({$where: fnSource}).toArray(), "server");
}

describe("RegExp.prototype.toJSON", function () {
    before(function () {
        coll.drop();
        assert.commandWorked(coll.insert({_id: 0}));
    });

    it("converts a RegExp to {$regex, $options}", function () {
        assert.eq({"$regex": "a.b", "$options": "i"}, /a.b/i.toJSON());
        const fn = `function() {
            const r = /a.b/i.toJSON();
            return r.$regex === "a.b" && r.$options === "i";
        }`;
        assert.eq(1, coll.find({$where: fn}).itcount());
    });

    for (const receiver of ["null", "undefined", "1.5", "'str'", "true", "Symbol('s')"]) {
        it(`rejects non-object receiver ${receiver}`, function () {
            runInShellAndServer(
                `function() { RegExp.prototype.toJSON.call(${receiver}); return true; }`,
                (f, where) =>
                    assert.throwsWithCode(
                        f,
                        ErrorCodes.BadValue,
                        [],
                        `${where}: receiver ${receiver}`,
                    ),
            );
        });
    }
});
