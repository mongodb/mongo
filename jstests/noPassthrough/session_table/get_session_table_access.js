/**
 * getSessionTable is test-only and requires the internal action, even on the admin database.
 * @tags: [disables_test_commands]
 */
import {describe, it} from "jstests/libs/mochalite.js";

describe("getSessionTable access", function () {
    it("reports disabled when the session table feature is off", function () {
        const node = MongoRunner.runMongod({
            setParameter: {featureFlagAsyncSessionTablePersistence: false},
        });
        try {
            const table = assert.commandWorked(node.adminCommand({getSessionTable: 1}));
            assert(!table.enabled);
            assert.eq([], table.entries);
        } finally {
            MongoRunner.stopMongod(node);
        }
    });
    it("is not registered when enableTestCommands is off", function () {
        const hadSetting = TestData.hasOwnProperty("enableTestCommands");
        const saved = TestData.enableTestCommands;
        let node;
        try {
            TestData.enableTestCommands = false;
            node = MongoRunner.runMongod();
            assert.commandFailedWithCode(
                node.adminCommand({getSessionTable: 1}),
                ErrorCodes.CommandNotFound,
            );
        } finally {
            // The shell enables test commands by default only when the property is absent.
            if (hadSetting) {
                TestData.enableTestCommands = saved;
            } else {
                delete TestData.enableTestCommands;
            }
            if (node) {
                MongoRunner.stopMongod(node);
            }
        }
    });
    it("requires internal authorization", function () {
        const node = MongoRunner.runMongod({auth: ""});
        try {
            const admin = node.getDB("admin");
            assert.commandWorked(
                admin.runCommand({createUser: "system", pwd: "pwd", roles: ["__system"]}),
            );
            assert(admin.auth("system", "pwd"));
            assert.commandWorked(
                admin.runCommand({createUser: "reader", pwd: "pwd", roles: ["readAnyDatabase"]}),
            );
            assert.commandWorked(admin.runCommand({getSessionTable: 1}));
            admin.logout();
            assert(admin.auth("reader", "pwd"));
            assert.commandFailedWithCode(
                admin.runCommand({getSessionTable: 1}),
                ErrorCodes.Unauthorized,
            );
            admin.logout();
            assert(admin.auth("system", "pwd"));
        } finally {
            MongoRunner.stopMongod(node);
        }
    });
});
