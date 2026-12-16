/**
 * @tags: [
 *    requires_fcv_83,
 *    grpc_incompatible,
 * ]
 */

if (_isWindows()) {
    quit();
}

const kMaxPendingConnLimit = 5;
const kProxyProtocolTimeoutSecs = 120;

function verifyNumberOfRejectedProxyConnections(conn, expected) {
    const admin = conn.getDB("admin");
    let observed = 0;
    // After `kProxyProtocolTimeoutSecs`, pending connections start timing out, so the count can't
    // be trusted after that anyway.
    const kTimeoutMS = kProxyProtocolTimeoutSecs * 1000;
    assert.soon(
        () => {
            observed = assert.commandWorked(admin.runCommand({serverStatus: 1})).network
                .connsRejectedDueToMaxPendingProxyProtocolHeader;
            return observed == expected;
        },
        () => `observed = ${observed}`,
        kTimeoutMS,
    );
}

/**
 * Opens connections to the proxy port that send nothing, and so stay pending until the PROXY
 * protocol timeout, and checks that those beyond `kMaxPendingConnLimit` are rejected.
 *
 * `seclEnabled` indicates whether the session establishment concurrency limiter (SECL) is enabled.
 * When `seclEnabled` is true, PROXY headers are read as data arrives on the wire. When
 * `seclEnabled` is false, PROXY headers are read by polling periodically.
 */
function runTest({seclEnabled = false} = {}) {
    const listenPort = allocatePort();
    const proxyPort = allocatePort();

    // The ingress code is the same for both `mongos` and `mongod`, so we just test against a
    // `mongod`.
    const conn = MongoRunner.runMongod({
        port: listenPort, // port to listen for direct connections.
        proxyPort: proxyPort, // port to listen for incoming proxy connections.
        setParameter: {
            proxyProtocolMaximumPendingConnections: kMaxPendingConnLimit,
            proxyProtocolTimeoutSecs: kProxyProtocolTimeoutSecs,
            featureFlagSessionEstablishmentConcurrencyLimiter: seclEnabled,
            sessionEstablishmentConcurrencyLimiterEnabled: seclEnabled,
        },
    });

    const pids = [];
    try {
        assert.eq(
            seclEnabled,
            assert.commandWorked(
                conn.adminCommand({
                    getParameter: 1,
                    sessionEstablishmentConcurrencyLimiterEnabled: 1,
                }),
            ).sessionEstablishmentConcurrencyLimiterEnabled,
        );

        verifyNumberOfRejectedProxyConnections(conn, 0);

        // Each connection stays open until its process is stopped. `exec 3<>...` opens the
        // connection in the shell, and `exec sleep` replaces the shell with a process that keeps it
        // open.
        for (let i = 0; i < 2 * kMaxPendingConnLimit; i++) {
            pids.push(
                _startMongoProgram(
                    "bash",
                    "-c",
                    `exec 3<>/dev/tcp/127.0.0.1/${proxyPort}; exec sleep 600`,
                ),
            );
        }

        verifyNumberOfRejectedProxyConnections(conn, kMaxPendingConnLimit);
    } finally {
        pids.forEach((pid) => stopMongoProgramByPid(pid));
        MongoRunner.stopMongod(conn);
    }
}

runTest({seclEnabled: false});
runTest({seclEnabled: true});
