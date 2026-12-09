/**
 * The keyVaultClient field of the Client Side Encryption options must be a Mongo connection when
 * it is present and not null or undefined. Non-object values used to be reinterpreted as JSObject
 * pointers by the encryption machinery and crashed the shell (SERVER-139773).
 */
import {CA_CERT, SERVER_CERT} from "jstests/ssl/libs/ssl_helpers.js";
import {after, before, describe, it} from "jstests/libs/mochalite.js";

const x509Options = {
    sslMode: "requireSSL",
    sslPEMKeyFile: SERVER_CERT,
    sslCAFile: CA_CERT,
};

const localKMS = {
    key: BinData(
        0,
        "tu9jUCBqZdwCelwE/EAm/4WqdxrSMi04B8e9uAV+m30rI1J2nhKZZtQjdvsSCwuI4erR6IEcEK+5eGUAODv43NDNIR9QheT2edWFewUfHKsl9cnzTc86meIzOmYl6drp",
    ),
};

const fleOptions = {
    kmsProviders: {local: localKMS},
    keyVaultNamespace: "test.keystore",
};

// Runs fn() and asserts it threw a BadValue error whose message names the keyVaultClient option.
function assertBadValueError(fn, opName) {
    let caught;
    try {
        fn();
    } catch (e) {
        caught = e;
    }
    assert(caught !== undefined, opName + " did not throw");
    assert.eq(ErrorCodes.BadValue, caught.code, opName + " threw an unexpected error", {
        error: caught,
    });
    assert(
        caught.message.includes("keyVaultClient"),
        opName + " error message does not mention keyVaultClient",
        {message: caught.message},
    );
}

describe("Rejecting non-Mongo keyVaultClient values", function () {
    let conn;

    before(function () {
        conn = MongoRunner.runMongod(x509Options);
    });

    after(function () {
        MongoRunner.stopMongod(conn);
    });

    it("rejects primitive keyVaultClient values without crashing the shell", function () {
        for (const badKeyVault of [1.5e-300, "keyvault", true]) {
            const opts = Object.merge(fleOptions, {keyVaultClient: badKeyVault});

            assertBadValueError(() => Mongo(conn.host, opts), "new Mongo(uri, options)");

            const m = new Mongo(conn.host);
            assertBadValueError(() => m.setAutoEncryption(opts), "Mongo.setAutoEncryption");
            assert.eq(
                undefined,
                m.getAutoEncryptionOptions(),
                "no auto-encryption should remain set after a failed call",
            );
        }

        // The shell survived every rejection.
        assert.eq(1, conn.adminCommand({ping: 1}).ok);
    });
});

describe("Preserving valid keyVaultClient values", function () {
    let conn;
    let kvConn;

    before(function () {
        conn = MongoRunner.runMongod(x509Options);
        kvConn = new Mongo(conn.host);
    });

    after(function () {
        assert.commandWorked(conn.getDB("test").runCommand({drop: "keystore"}));
        MongoRunner.stopMongod(conn);
    });

    it("creates a working encrypted connection from a real Mongo keyVaultClient", function () {
        const keystore = kvConn.getCollection("test.keystore");
        const keysBefore = keystore.countDocuments({});

        const m = new Mongo(conn.host, Object.merge(fleOptions, {keyVaultClient: kvConn}));
        m.getKeyVault().createKey("local", ["mongoKey"]);

        assert.eq(
            keysBefore + 1,
            keystore.countDocuments({}),
            "the key vault connection should hold the created data key",
        );
    });

    it("falls back to the implicit connection when keyVaultClient is omitted or null", function () {
        assert.doesNotThrow(() => Mongo(conn.host, fleOptions));
        assert.doesNotThrow(() =>
            Mongo(conn.host, Object.merge(fleOptions, {keyVaultClient: null})),
        );
    });

    it("accepts a real Mongo keyVaultClient in setAutoEncryption", function () {
        const m = new Mongo(conn.host);
        assert.eq(true, m.setAutoEncryption(Object.merge(fleOptions, {keyVaultClient: kvConn})));
    });
});
