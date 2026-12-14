// Commands that can fail transiently, so a naked assertion on them passing is flaky.
const FLAKY_COMMANDS = new Set(["replSetStepUp", "replSetStepDown"]);

// Assertions that fail on a bad response.
const ASSERTIONS = new Set([
    "assert.commandWorked",
    "assert.commandWorkedIgnoringWriteConcernErrors",
]);

// APIs that can execute flaky operations.
const RUN_COMMAND_METHODS = new Set(["adminCommand", "runCommand"]);

// Helpers that retry the function passed to them even if it throws an error.
const RETRY_WRAPPERS = new Set(["assert.soonNoExcept", "assert.retryNoExcept"]);

// Returns "foo" for foo(...) and "a.b" for a.b(...).
function calleeName(callee) {
    if (callee.type === "Identifier") {
        return callee.name;
    }
    if (
        callee.type === "MemberExpression" &&
        !callee.computed &&
        callee.object.type === "Identifier"
    ) {
        return `${callee.object.name}.${callee.property.name}`;
    }
    return null;
}

// Returns the command name `cmd` for `<expr>.command({cmd: ...})`.
function commandName(node) {
    if (node?.type !== "CallExpression") {
        return null;
    }
    const {callee} = node;
    if (callee.type !== "MemberExpression" || callee.computed) {
        return null;
    }
    if (!RUN_COMMAND_METHODS.has(callee.property.name)) {
        return null;
    }
    const first =
        node.arguments[0]?.type === "ObjectExpression" ? node.arguments[0].properties[0] : null;
    if (first?.type !== "Property" || first.computed) {
        return null;
    }
    return first.key.name ?? String(first.key.value);
}

// Returns true if a function with the given ancestors is within one of RETRY_WRAPPERS.
function isInsideRetryWrapper(ancestors) {
    return ancestors.some((node, i) => {
        if (node.type !== "ArrowFunctionExpression" && node.type !== "FunctionExpression") {
            return false;
        }
        const parent = ancestors[i - 1];
        return (
            parent?.type === "CallExpression" &&
            parent.arguments.includes(node) &&
            RETRY_WRAPPERS.has(calleeName(parent.callee))
        );
    });
}

export default {
    meta: {
        type: "problem",
        docs: {
            description:
                "Disallow asserting that a command likely to be flaky succeeds on its first attempt",
        },
        messages: {
            oneShot:
                "'{{cmd}}' can fail transiently: asserting that it succeeds on the first try is flaky. Retry it instead: " +
                "'assert.soonNoExcept(() => { assert.commandWorked(...); return true; })'. If the test actually requires " +
                "the first attempt to succeed, add '// eslint-disable-next-line mongodb/no-naked-repl-oneshots' " +
                "with a comment explaining why.",
        },
    },

    create(context) {
        return {
            CallExpression(node) {
                if (!ASSERTIONS.has(calleeName(node.callee))) {
                    return;
                }
                const cmd = commandName(node.arguments[0]);
                if (cmd === null || !FLAKY_COMMANDS.has(cmd)) {
                    return;
                }
                if (isInsideRetryWrapper(context.sourceCode.getAncestors(node))) {
                    return;
                }
                context.report({node, messageId: "oneShot", data: {cmd}});
            },
        };
    },
};
