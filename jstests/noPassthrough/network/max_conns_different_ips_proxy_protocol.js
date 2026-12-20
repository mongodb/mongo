/**
 * Tests which IP decides whether the max connections overrides exempt a proxied connection. Without
 * the Session Establishment Concurrency Limiter (SECL), the sourceClient IP decides, and the load
 * balancer IP does not. With SECL, neither does: proxied connections are never exempt.
 *
 * Maximum connection overrides are not implemented for gRPC.
 * @tags: [
 *      requires_fcv_81,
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

const ingressPort = allocatePort();
const egressPort = allocatePort();
const ip = get_ipaddr();
const exemptIP = "127.0.0.1";
const kConfiguredMaxConns = 5;

// The config exempts 127.0.0.1 from maxConns. The proxy server connects to the server from
// `proxyIP` and accepts clients on `sourceIP`, which becomes the sourceClient.
function runTest({proxyIP, sourceIP}) {
    const rs = new ReplSetTest({
        nodes: 1,
        nodeOptions: {
            "proxyPort": egressPort,
            config: "jstests/noPassthrough/libs/max_conns_override_config.yaml",
        },
    });
    rs.startSet();
    rs.initiate();

    const expectExempt =
        !isSessionEstablishmentConcurrencyLimiterEnabled(rs.getPrimary()) && sourceIP == exemptIP;
    jsTest.log.info("Testing proxied connections", {proxyIP, sourceIP, expectExempt});

    const proxyServer = new ProxyProtocolServer(ingressPort, egressPort, 1);
    proxyServer.egress_address = proxyIP;
    proxyServer.ingress_address = sourceIP;
    proxyServer.start();

    // The test's own connection to the node is the first of maxConns.
    const conns = [];
    for (let i = 0; i < kConfiguredMaxConns - 1; i++) {
        const conn = new Mongo(`mongodb://${sourceIP}:${ingressPort}`);
        assert.neq(null, conn, "Client was unable to connect");
        assert.commandWorked(conn.getDB("admin").runCommand({hello: 1}));
        conns.push(conn);
    }

    if (expectExempt) {
        const conn = new Mongo(`mongodb://${sourceIP}:${ingressPort}`);
        assert.neq(null, conn, "Client was unable to connect past maxConns");
        assert.commandWorked(conn.getDB("admin").runCommand({hello: 1}));
        conns.push(conn);
    } else {
        let conn;
        try {
            conn = new Mongo(`mongodb://${sourceIP}:${ingressPort}`);
        } catch (e) {
            jsTest.log.info("Connection past maxConns failed as expected", {error: e.message});
        }
        assert.eq(null, conn, "Client connected past maxConns when it should have failed");
    }

    conns.forEach((c) => c.close());
    proxyServer.stop();
    rs.stopSet();
}

runTest({proxyIP: ip, sourceIP: exemptIP});
runTest({proxyIP: exemptIP, sourceIP: ip});
runTest({proxyIP: exemptIP, sourceIP: exemptIP});
