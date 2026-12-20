/**
 * Verifies that the server rejects proxy connections beyond the limit on connections pending the
 * proxy protocol header. With the Session Establishment Concurrency Limiter (SECL), that limit is
 * replaced by the limit on connections pending establishment.
 * @tags: [
 *    requires_fcv_83,
 *    grpc_incompatible,
 * ]
 */

if (_isWindows()) {
    quit();
}

const kMaxPendingConnLimit = 5;
const kPendingTimeoutSecs = 120;
const kProxyMetric = "connsRejectedDueToMaxPendingProxyProtocolHeader";
const kEstablishmentMetric = "connsRejectedDueToMaxPendingEstablishment";

function verifyNumberOfRejectedConnections(conn, metric, expected) {
    const admin = conn.getDB("admin");
    let observed = 0;
    // Once pending connections start timing out, the count can no longer be trusted.
    assert.soon(
        () => {
            observed = assert.commandWorked(admin.runCommand({serverStatus: 1})).network[metric];
            return observed == expected;
        },
        () => `${metric}: observed ${observed}, expected ${expected}`,
        kPendingTimeoutSecs * 1000,
    );
}

/**
 * Opens connections to the proxy port that send nothing, and so stay pending until they time
 * out, and checks that those beyond `kMaxPendingConnLimit` are rejected.
 *
 * `seclEnabled` indicates whether the session establishment concurrency limiter (SECL) is enabled.
 * When `seclEnabled` is true, PROXY headers are read as data arrives on the wire, and the limit on
 * connections pending establishment applies instead. When `seclEnabled` is false, PROXY headers
 * are read by polling periodically.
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
            ingressEstablishmentMaxPendingConnections: kMaxPendingConnLimit,
            proxyProtocolTimeoutSecs: kPendingTimeoutSecs,
            ingressEstablishmentTimeoutMillis: kPendingTimeoutSecs * 1000,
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

        const rejectedMetric = seclEnabled ? kEstablishmentMetric : kProxyMetric;
        verifyNumberOfRejectedConnections(conn, rejectedMetric, 0);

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

        verifyNumberOfRejectedConnections(conn, rejectedMetric, kMaxPendingConnLimit);
        if (seclEnabled) {
            verifyNumberOfRejectedConnections(conn, kProxyMetric, 0);
        }
    } finally {
        pids.forEach((pid) => stopMongoProgramByPid(pid));
        MongoRunner.stopMongod(conn);
    }
}

runTest({seclEnabled: false});
runTest({seclEnabled: true});
