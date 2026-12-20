/**
 * Tests which IP decides whether the connection establishment rate-limiter bypass list exempts a
 * proxied connection. Without the Session Establishment Concurrency Limiter (SECL), the
 * sourceClient IP decides, and the load balancer IP does not. With SECL, neither does: proxied
 * connections are never exempt.
 *
 * IP-based overrides are not implemented for gRPC.
 * @tags: [
 *      grpc_incompatible,
 * ]
 */

if (_isWindows()) {
    quit();
}

import {get_ipaddr} from "jstests/libs/network/host_ipaddr.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";
import {isSessionEstablishmentConcurrencyLimiterEnabled} from "jstests/libs/network/session_establishment_util.js";
import {ProxyProtocolServer} from "jstests/sharding/libs/proxy_protocol.js";

const getEstablishmentRateLimitStats = (conn) => {
    const stats = assert.commandWorked(conn.adminCommand({serverStatus: 1})).connections
        .establishmentRateLimit;
    jsTest.log.info("Establishment rate limit stats", {stats});
    return stats;
};

const ingressPort = allocatePort();
const egressPort = allocatePort();
const nonExemptIP = get_ipaddr();
const exemptIP = "127.0.0.1";

const rs = new ReplSetTest({
    nodes: 1,
    nodeOptions: {
        "proxyPort": egressPort,
        setParameter: {
            ingressConnectionEstablishmentRateLimiterEnabled: true,
            ingressConnectionEstablishmentRatePerSec: 1,
            ingressConnectionEstablishmentBurstCapacitySecs: 1,
            ingressConnectionEstablishmentMaxQueueDepth: 0,
            ingressConnectionEstablishmentRateLimiterBypass: {ranges: [exemptIP]},
        },
    },
});
rs.startSet();
rs.initiate();
const primary = rs.getPrimary();

const seclEnabled = isSessionEstablishmentConcurrencyLimiterEnabled(primary);

// The proxy server connects to the server from `proxyIP` and accepts clients on `sourceIP`, which
// becomes the sourceClient.
function runTest({proxyIP, sourceIP}) {
    const expectExempt = !seclEnabled && sourceIP == exemptIP;
    jsTest.log.info("Testing proxied connections", {proxyIP, sourceIP, expectExempt});
    const proxyServer = new ProxyProtocolServer(ingressPort, egressPort, 1);
    proxyServer.egress_address = proxyIP;
    proxyServer.ingress_address = sourceIP;
    proxyServer.start();

    const before = getEstablishmentRateLimitStats(primary);

    if (expectExempt) {
        // Make sure multiple connections can get through past the rate limit.
        const numConnections = 10;
        for (let i = 0; i < numConnections; i++) {
            const conn = new Mongo(`mongodb://${sourceIP}:${ingressPort}`);
            assert.commandWorked(conn.getDB("admin").runCommand({hello: 1}));
            conn.close();
        }
        assert.soon(
            () =>
                getEstablishmentRateLimitStats(primary).exempted >=
                before.exempted + numConnections,
        );
        proxyServer.stop();
        return;
    }

    // The connection attempts will outpace the refreshRate of 1 and fail due to queueing being
    // disabled.
    assert.soon(() => {
        try {
            new Mongo(`mongodb://${sourceIP}:${ingressPort}`).close();
        } catch (e) {
            // The rejected establishment is normally a graceful FIN ("Connection closed by peer"),
            // but depending on socket timing/buffering the OS may deliver it as a reset or abort.
            // Accept any of these, matching the sibling exemption tests.
            return (
                e.message.includes("Connection closed by peer") ||
                e.message.includes("Connection reset by peer") ||
                e.message.includes("established connection was aborted") ||
                e.message.includes("Broken pipe")
            );
        }
        return false;
    });

    assert.soon(() => getEstablishmentRateLimitStats(primary).rejected > before.rejected);
    assert.eq(getEstablishmentRateLimitStats(primary).exempted, before.exempted);

    proxyServer.stop();
}

runTest({proxyIP: nonExemptIP, sourceIP: exemptIP});
runTest({proxyIP: exemptIP, sourceIP: nonExemptIP});
runTest({proxyIP: exemptIP, sourceIP: exemptIP});

rs.stopSet();
