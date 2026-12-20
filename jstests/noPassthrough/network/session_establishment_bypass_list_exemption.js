/**
 * Verifies that, with the Session Establishment Concurrency Limiter (SECL), connections from
 * addresses in ingressConnectionEstablishmentRateLimiterBypass are admitted while the main
 * listener's limit on connections pending establishment is reached. With a priority port, they are
 * established on the priority listener. Without one, they are admitted beyond the limit, but still
 * count toward it.
 * @tags: [
 *    requires_fcv_83,
 *    grpc_incompatible,
 * ]
 */
import {get_ipaddr} from "jstests/libs/network/host_ipaddr.js";
import {isSessionEstablishmentConcurrencyLimiterEnabled} from "jstests/libs/network/session_establishment_util.js";

if (_isWindows()) {
    quit();
}

const kMaxPending = 2;
const kHoldSecs = 120;
const kExemptIP = "127.0.0.1";
const kNonExemptIP = get_ipaddr();

function networkStat(conn, name) {
    return assert.commandWorked(conn.adminCommand({serverStatus: 1})).network[name];
}

function awaitNetworkStat(conn, name, expected) {
    let observed;
    assert.soon(
        () => (observed = networkStat(conn, name)) == expected,
        () => `${name}: observed ${observed}, expected ${expected}`,
    );
}

function holdConnections(pids, ip, port, n) {
    for (let i = 0; i < n; i++) {
        pids.push(
            _startMongoProgram({
                args: ["bash", "-c", `exec 3<>/dev/tcp/${ip}/${port} && sleep ${kHoldSecs}`],
            }),
        );
    }
}

function stopHolders(pids) {
    while (pids.length) {
        stopMongoProgramByPid(pids[pids.length - 1]);
        pids.pop();
    }
}

function cleanup(conn, holders) {
    try {
        stopHolders(holders);
    } finally {
        MongoRunner.stopMongod(conn);
    }
}

function ping(ip, port) {
    assert.commandWorked(new Mongo(`mongodb://${ip}:${port}`).adminCommand({ping: 1}));
}

function startMongod(extraOptions) {
    return MongoRunner.runMongod({
        ...extraOptions,
        setParameter: {
            featureFlagSessionEstablishmentConcurrencyLimiter: true,
            sessionEstablishmentConcurrencyLimiterEnabled: true,
            ingressEstablishmentMaxPendingConnections: kMaxPending,
            ingressConnectionEstablishmentRateLimiterBypass: {ranges: [kExemptIP]},
        },
    });
}

const kRejected = "connsRejectedDueToMaxPendingEstablishment";
const kPending = "connsPendingEstablishment";
const kExempted = "connsEstablishmentExempted";

jsTest.log.info(
    "With a priority port, exempt connections are established on the priority listener",
);
{
    const port = allocatePort();
    const conn = startMongod({port, priorityPort: allocatePort()});
    const holders = [];
    try {
        assert(isSessionEstablishmentConcurrencyLimiterEnabled(conn), "SECL is not enabled");
        holdConnections(holders, kNonExemptIP, port, kMaxPending + 1);
        awaitNetworkStat(conn, kRejected, 1);
        awaitNetworkStat(conn, kPending, kMaxPending);

        const exemptedBefore = networkStat(conn, kExempted);
        ping(kExemptIP, port);
        assert.eq(networkStat(conn, kExempted), exemptedBefore + 1);
        assert.eq(networkStat(conn, kRejected), 1);
    } finally {
        cleanup(conn, holders);
    }
}

jsTest.log.info(
    "Without a priority port, exempt connections count toward the main listener's limit",
);
{
    const port = allocatePort();
    const conn = startMongod({port});
    const exemptHolders = [];
    const nonExemptHolders = [];
    try {
        assert(isSessionEstablishmentConcurrencyLimiterEnabled(conn), "SECL is not enabled");
        const exemptedBefore = networkStat(conn, kExempted);
        holdConnections(exemptHolders, kExemptIP, port, kMaxPending + 1);
        awaitNetworkStat(conn, kPending, kMaxPending + 1);
        assert.eq(networkStat(conn, kExempted), exemptedBefore + kMaxPending + 1);
        ping(kExemptIP, port);
        assert.eq(networkStat(conn, kRejected), 0);

        holdConnections(nonExemptHolders, kNonExemptIP, port, 1);
        awaitNetworkStat(conn, kRejected, 1);

        stopHolders(exemptHolders);
        awaitNetworkStat(conn, kPending, 0);
        ping(kNonExemptIP, port);
        assert.eq(networkStat(conn, kRejected), 1);
    } finally {
        cleanup(conn, [...exemptHolders, ...nonExemptHolders]);
    }
}
