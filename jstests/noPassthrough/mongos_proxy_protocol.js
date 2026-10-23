/**
 * Verify mongos supports proxy protocol connections.
 * @tags: [
 *    # TODO (SERVER-97257): Re-enable this test or add an explanation why it is incompatible.
 *    embedded_router_incompatible,
 *    requires_fcv_70,
 *    grpc_incompatible,
 *    # Hangs on the macOS 15 CI hosts (harness/platform, not a product defect). Re-enable
 *    # after root-causing. (SERVER-135252)
 *    incompatible_with_macos,
 * ]
 */

load("jstests/noPassthrough/libs/proxy_protocol_helpers.js");

if (_isWindows()) {
    quit();
}

const ingressPort = allocatePort();
const egressPort = allocatePort();

testProxyProtocolShardedCluster(ingressPort, egressPort, 1, emptyMessageTest);
testProxyProtocolShardedCluster(ingressPort, egressPort, 2, emptyMessageTest);

testProxyProtocolShardedCluster(ingressPort, egressPort, 1, fuzzingTest);
testProxyProtocolShardedCluster(ingressPort, egressPort, 2, fuzzingTest);
