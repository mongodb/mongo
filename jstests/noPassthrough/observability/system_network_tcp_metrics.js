/**
 * Tests that the kernel's host-wide TCP loss counters are reported in serverStatus under
 * metrics.system.network.tcp.
 *
 * Packet loss cannot be provoked on demand, so the test checks each reported value against what
 * the kernel itself reports before and after the server samples it. The same checks run against a
 * standalone mongod (with FTDC disabled) and against a mongos in a sharded cluster. Every node is
 * started with featureFlagOtelMetrics enabled, since the periodic sampling behind these counters
 * is part of the OpenTelemetry metrics installation.
 *
 * @tags: [requires_otel_build]
 */
import {after, before, describe, it} from "jstests/libs/mochalite.js";
import {getNetStatObj} from "jstests/libs/netstat.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";
import {isLinux} from "jstests/libs/server_security/os_helpers.js";

if (!isLinux()) {
    jsTest.log.info("Skipping test since /proc/net is only available on Linux platforms.");
    quit();
}

// serverStatus field -> [section, name] of the kernel counter it mirrors.
const kCounters = {
    retransmittedSegments: ["Tcp", "RetransSegs"],
    fastRetransmits: ["TcpExt", "TCPFastRetrans"],
    retransmitTimeouts: ["TcpExt", "TCPTimeouts"],
    lostRetransmits: ["TcpExt", "TCPLostRetransmit"],
    sackRecoveries: ["TcpExt", "TCPSackRecovery"],
    delayedAckLost: ["TcpExt", "DelayedACKLost"],
    listenOverflows: ["TcpExt", "ListenOverflows"],
};

/** Returns the kernel's current value of every counter in kCounters, keyed by field. */
function readKernelCounters() {
    const sections = {
        ...getNetStatObj("/proc/net/snmp"),
        ...getNetStatObj("/proc/net/netstat"),
    };
    return Object.fromEntries(
        Object.entries(kCounters).map(([field, [section, name]]) => {
            const value = Number(sections[section]?.[name]);
            assert(Number.isInteger(value), "kernel does not report a TCP counter", {
                section,
                name,
            });
            return [field, value];
        }),
    );
}

/**
 * Checks that the server behind `adminDb` reports each kernel TCP counter in serverStatus. The
 * kernel's counters never decrease, so each reported value is bounded between kernel readings taken
 * before and after the server samples it. Shared by every topology under test.
 */
function assertServerStatusTracksKernel(adminDb) {
    // The kernel's counters never decrease, so these are lower bounds for anything the server
    // reports from now on.
    const kernelBefore = readKernelCounters();
    if (Object.values(kernelBefore).every((value) => value === 0)) {
        // A server that never samples the kernel reports 0 too, and would pass every check.
        jsTest.log.info(
            "Every kernel TCP loss counter is 0, so this run cannot tell whether the server samples them",
            {kernelBefore},
        );
    }

    const fields = Object.keys(kCounters);
    let tcp;
    // The counters are 0 until the server takes its first sample.
    assert.soon(
        () => {
            tcp = assert.commandWorked(adminDb.runCommand({serverStatus: 1})).metrics.system.network
                .tcp;
            return fields.every((field) => tcp[field] >= kernelBefore[field]);
        },
        () => ({
            msg: "serverStatus never caught up to the kernel's TCP counters",
            tcp,
            kernelBefore,
        }),
    );

    const kernelAfter = readKernelCounters();
    for (const field of fields) {
        assert.betweenIn(
            kernelBefore[field],
            Number(tcp[field]),
            kernelAfter[field],
            "serverStatus TCP counter is outside of the range the kernel reported",
            {field, tcp, kernelBefore, kernelAfter},
        );
    }
}

describe("host-wide TCP loss counters on a standalone mongod", function () {
    before(function () {
        this.mongod = MongoRunner.runMongod({
            // The sampling job behind the counters is installed with the OpenTelemetry metrics.
            setParameter: {diagnosticDataCollectionEnabled: false, featureFlagOtelMetrics: true},
        });
        this.adminDb = this.mongod.getDB("admin");
    });

    after(function () {
        MongoRunner.stopMongod(this.mongod);
    });

    it("reports the kernel's values in serverStatus", function () {
        assertServerStatusTracksKernel(this.adminDb);
    });
});

describe("host-wide TCP loss counters on a mongos", function () {
    before(function () {
        const otelParam = {setParameter: {featureFlagOtelMetrics: true}};
        this.st = new ShardingTest({
            shards: 1,
            configOptions: {...otelParam},
            rsOptions: {...otelParam},
            mongosOptions: {...otelParam},
        });
        this.adminDb = this.st.s.getDB("admin");
    });

    after(function () {
        this.st.stop();
    });

    it("reports the kernel's values in serverStatus", function () {
        assertServerStatusTracksKernel(this.adminDb);
    });
});
