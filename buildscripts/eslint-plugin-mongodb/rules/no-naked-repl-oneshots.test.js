import {RuleTester} from "eslint";
import {after, describe, it} from "node:test";

import rule from "./no-naked-repl-oneshots.js";

// Wire RuleTester into node:test.
RuleTester.describe = describe;
RuleTester.it = it;
RuleTester.itOnly = it.only;
RuleTester.afterAll = after;

const ruleTester = new RuleTester({
    languageOptions: {ecmaVersion: 2022, sourceType: "script"},
});

const err = (cmd) => [{messageId: "oneShot", data: {cmd}}];

ruleTester.run("no-naked-repl-oneshots", rule, {
    valid: [
        // Wrapped in a retry helper, with either an arrow or regular function.
        `assert.soonNoExcept(() => { assert.commandWorked(db.adminCommand({replSetStepUp: 1})); return true; });`,
        `assert.soonNoExcept(function () { assert.commandWorked(db.adminCommand({replSetStepUp: 1})); return true; });`,
        `assert.retryNoExcept(() => { assert.commandWorked(node.adminCommand({replSetStepDown: 60})); }, "msg", 5);`,
        // Nested inside another block within the wrapper.
        `assert.soonNoExcept(() => { if (x) { assert.commandWorked(db.adminCommand({replSetStepUp: 1})); } return true; });`,
        // Wrapped inside a wrapper nested in an unrelated function.
        `function f() { assert.soonNoExcept(() => { assert.commandWorked(db.adminCommand({replSetStepUp: 1})); return true; }); }`,
        // Non-flaky commands.
        `assert.commandWorked(db.adminCommand({ping: 1}));`,
        `assert.commandWorked(db.runCommand({replSetGetStatus: 1}));`,
        // Flaky command in a non-first key position is not the command name.
        `assert.commandWorked(db.adminCommand({ping: 1, replSetStepUp: 1}));`,
        // Not an asserting call.
        `db.adminCommand({replSetStepUp: 1});`,
        `assert.commandFailedWithCode(db.adminCommand({replSetStepUp: 1}), ErrorCodes.X);`,
        `foo(db.adminCommand({replSetStepUp: 1}));`,
        // Not a runCommand/adminCommand call.
        `assert.commandWorked(db.function({replSetStepUp: 1}));`,
        `assert.commandWorked(replSetStepUp());`,
        // Argument is not an object literal / has unanalyzable shape.
        `assert.commandWorked(db.adminCommand(cmd));`,
        `assert.commandWorked(db.adminCommand({}));`,
        `assert.commandWorked(db.adminCommand({[name]: 1}));`,
        `assert.commandWorked(db.adminCommand({...opts, replSetStepUp: 1}));`,
        `assert.commandWorked(res);`,
        `assert.commandWorked();`,
        // Computed member callee is ignored.
        `assert["commandWorked"](db.adminCommand({replSetStepUp: 1}));`,
    ],

    invalid: [
        {
            code: `assert.commandWorked(db.adminCommand({replSetStepUp: 1}));`,
            errors: err("replSetStepUp"),
        },
        {
            code: `assert.commandWorked(db.adminCommand({replSetStepDown: 60}));`,
            errors: err("replSetStepDown"),
        },
        {
            code: `assert.commandWorkedIgnoringWriteConcernErrors(db.adminCommand({replSetStepDown: 60}));`,
            errors: err("replSetStepDown"),
        },
        {
            code: `assert.commandWorked(db.runCommand({replSetStepUp: 1}));`,
            errors: err("replSetStepUp"),
        },
        {
            code: `assert.commandWorked(rst.getPrimary().getDB("admin").adminCommand({replSetStepDown: 1, force: true}));`,
            errors: err("replSetStepDown"),
        },
        {
            code: `assert.commandWorked(db.adminCommand({"replSetStepUp": 1}));`,
            errors: err("replSetStepUp"),
        },
        {
            code: `foo(() => { assert.commandWorked(db.adminCommand({replSetStepUp: 1})); });`,
            errors: err("replSetStepUp"),
        },
        {
            code: `function f() { assert.commandWorked(db.adminCommand({replSetStepUp: 1})); }`,
            errors: err("replSetStepUp"),
        },
        {
            code: `assert.soon(() => { assert.commandWorked(db.adminCommand({replSetStepUp: 1})); return true; });`,
            errors: err("replSetStepUp"),
        },
        {
            code: `assert.retry(() => { assert.commandWorked(db.adminCommand({replSetStepUp: 1})); return true; });`,
            errors: err("replSetStepUp"),
        },
        {
            code: `assert.soonNoExcept(() => true); assert.commandWorked(db.adminCommand({replSetStepUp: 1}));`,
            errors: err("replSetStepUp"),
        },
        {
            code: `assert.soonNoExcept(assert.commandWorked(db.adminCommand({replSetStepUp: 1})));`,
            errors: err("replSetStepUp"),
        },
        {
            code: `assert.soonNoExcept(() => true, assert.commandWorked(db.adminCommand({replSetStepUp: 1})));`,
            errors: err("replSetStepUp"),
        },
        {
            code: `assert.commandWorked(db.adminCommand({replSetStepUp: 1})); assert.commandWorked(db.adminCommand({replSetStepDown: 1}));`,
            errors: [...err("replSetStepUp"), ...err("replSetStepDown")],
        },
    ],
});
