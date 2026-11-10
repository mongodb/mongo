/**
 * Tests MONGODB-X509 authentication by a client without a certificate whose user name contains an
 * OID that OpenSSL cannot render.
 */
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {funWithArgs} from "jstests/libs/parallel_shell_helpers.js";
import {checkLog} from "src/mongo/shell/check_log.js";

const kOverlongOidUser = "1.2" + ".1".repeat(600) + "=x";
const kFailedToAuthenticateLogId = 5286307;
const kAbandonedSpeculativeX509Attrs = {
    isSpeculative: true,
    mechanism: "MONGODB-X509",
    result: ErrorCodes.AuthenticationAbandoned,
};

// Returns the hex encoding of the BSON document {u: str}. Only handles ASCII strings.
function x509PayloadHex(str) {
    const le32 = (n) => [n & 0xff, (n >> 8) & 0xff, (n >> 16) & 0xff, (n >> 24) & 0xff];
    const chars = Array.from(str, (c) => c.charCodeAt(0));
    const element = [0x02, "u".charCodeAt(0), 0x00, ...le32(chars.length + 1), ...chars, 0x00];
    const doc = [...le32(4 + element.length + 1), ...element, 0x00];
    return doc.map((b) => b.toString(16).padStart(2, "0")).join("");
}

// Sends a hello whose speculative MONGODB-X509 authentication fails, which leaves the
// authentication session open, and returns the connection. Also runs in a parallel shell.
function sendSpeculativeX509Hello(host, user) {
    const conn = new Mongo("mongodb://" + host + "/?tls=false");
    const res = assert.commandWorked(
        conn.getDB("$external").runCommand({
            hello: 1,
            speculativeAuthenticate: {
                authenticate: 1,
                mechanism: "MONGODB-X509",
                user,
                db: "$external",
            },
        }),
    );
    assert(!res.hasOwnProperty("speculativeAuthenticate"), "unexpected speculative auth", {res});
    return conn;
}

describe("MONGODB-X509 user name with an over-long OID", function () {
    let mongod;

    before(function () {
        mongod = MongoRunner.runMongod({
            auth: "",
            tlsMode: "preferTLS",
            tlsCertificateKeyFile: getX509Path("server.pem"),
            tlsCAFile: getX509Path("ca.pem"),
            clusterAuthMode: "x509",
            setParameter: {enableDetailedConnectionHealthMetricLogLines: true},
        });
        const admin = mongod.getDB("admin");
        admin.createUser({user: "admin", pwd: "pwd", roles: ["root"]});
        assert(admin.auth("admin", "pwd"));
    });

    after(function () {
        MongoRunner.stopMongod(mongod);
    });

    // The ssl suite configures the shell with --tls globally; tls=false in the URI yields a
    // plaintext connection with no client certificate.
    function connectNoCert() {
        return new Mongo("mongodb://" + mongod.host + "/?tls=false");
    }

    function countAbandonedSpeculativeX509() {
        const messages = checkLog.getFilteredLogMessages(
            mongod,
            kFailedToAuthenticateLogId,
            kAbandonedSpeculativeX509Attrs,
        );
        assert(Array.isArray(messages), "failed to read the server log", {messages});
        return messages.length;
    }

    function assertServerAlive() {
        const conn = connectNoCert();
        assert.commandWorked(conn.adminCommand({ping: 1}));
        conn.close();
    }

    it("authenticate fails with AuthenticationFailed", function () {
        const conn = connectNoCert();
        assert.commandFailedWithCode(
            conn.getDB("$external").runCommand({
                authenticate: 1,
                mechanism: "MONGODB-X509",
                user: kOverlongOidUser,
            }),
            ErrorCodes.AuthenticationFailed,
        );
        conn.close();
        assertServerAlive();
    });

    it("saslStart fails with AuthenticationFailed", function () {
        const conn = connectNoCert();
        assert.commandFailedWithCode(
            conn.getDB("$external").runCommand({
                saslStart: 1,
                mechanism: "MONGODB-X509",
                payload: HexData(0, x509PayloadHex(kOverlongOidUser)),
            }),
            ErrorCodes.AuthenticationFailed,
        );
        conn.close();
        assertServerAlive();
    });

    it("survives a disconnect after a failed speculative hello", function () {
        const abandonedBefore = countAbandonedSpeculativeX509();
        // Mongo.close() doesn't close the socket, so disconnect by exiting a parallel shell.
        const awaitShell = startParallelShell(
            funWithArgs(sendSpeculativeX509Hello, mongod.host, kOverlongOidUser),
            undefined /* port */,
            true /* noConnect */,
        );
        awaitShell();
        assert.soon(() => countAbandonedSpeculativeX509() > abandonedBefore);
        assertServerAlive();
    });

    it("survives a new session after a failed speculative hello", function () {
        const abandonedBefore = countAbandonedSpeculativeX509();
        const conn = sendSpeculativeX509Hello(mongod.host, kOverlongOidUser);
        // saslSupportedMechs starts a new authentication session, abandoning the speculative one.
        assert.commandWorked(conn.adminCommand({hello: 1, saslSupportedMechs: "$external.x"}));
        assert.eq(countAbandonedSpeculativeX509(), abandonedBefore + 1);
        conn.close();
        assertServerAlive();
    });
});
