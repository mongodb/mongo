/**
 * Tests that serverStatus on both mongod and mongos reports the configured value of
 * internalQueryMaxMemoryUsageBytesPerOperation at
 * metrics.query.configuredMaxMemoryUsageBytesPerOperation: the default at startup, a value passed
 * via --setParameter, and runtime setParameter changes. Also covers startup with an OTel exporter
 * configured, which resets every gauge to zero during startup and must not erase the default or a
 * --setParameter override.
 *
 * @tags: [
 *   requires_fcv_90,
 * ]
 */

import {after, afterEach, before, describe, it} from "jstests/libs/mochalite.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";
import {otelFileExportParams} from "jstests/noPassthrough/observability/libs/otel_metrics_file_export_helpers.js";

const kKnob = "internalQueryMaxMemoryUsageBytesPerOperation";

function getKnob(conn) {
    const res = assert.commandWorked(conn.adminCommand({getParameter: 1, [kKnob]: 1}));
    return Number(res[kKnob]);
}

function getMetric(conn) {
    const status = assert.commandWorked(conn.adminCommand({serverStatus: 1}));
    return Number(status.metrics.query.configuredMaxMemoryUsageBytesPerOperation);
}

// Every test case starts a fresh process so it can choose its own startup parameters.
let st = null;
const binaries = [
    {
        name: "mongod",
        setUp() {},
        tearDown() {},
        start: (setParameter) => MongoRunner.runMongod({setParameter}),
        stop: (conn) => MongoRunner.stopMongod(conn),
    },
    {
        name: "mongos",
        // Each mongos attaches to one shared cluster rather than starting a cluster per case.
        setUp() {
            st = new ShardingTest({shards: 1});
        },
        tearDown() {
            st.stop();
            st = null;
        },
        start: (setParameter) =>
            MongoRunner.runMongos({configdb: st.configRS.getURL(), setParameter}),
        stop: (conn) => MongoRunner.stopMongos(conn),
    },
];

describe("metrics.query.configuredMaxMemoryUsageBytesPerOperation", function () {
    for (const binary of binaries) {
        describe(`on ${binary.name}`, function () {
            let conn = null;

            before(function () {
                binary.setUp();
            });

            after(function () {
                binary.tearDown();
            });

            afterEach(function () {
                if (conn) {
                    binary.stop(conn);
                    conn = null;
                }
            });

            it("reports the computed default at startup", function () {
                conn = binary.start({});

                const defaultValue = getKnob(conn);
                assert.gt(defaultValue, 0);
                assert.eq(defaultValue, getMetric(conn));
            });

            it("reflects a runtime setParameter immediately", function () {
                conn = binary.start({});

                const newValue = 64 * 1024 * 1024;
                assert.commandWorked(conn.adminCommand({setParameter: 1, [kKnob]: newValue}));
                assert.eq(newValue, getMetric(conn));
            });

            it("reports a value passed via --setParameter at startup", function () {
                const startupValue = 128 * 1024 * 1024;
                conn = binary.start({[kKnob]: startupValue});

                assert.eq(startupValue, getKnob(conn));
                assert.eq(startupValue, getMetric(conn));
            });

            // Configuring an exporter makes startup reset every gauge to zero after global
            // initializers, so the value must be republished after that reset. On builds without
            // OTel the exporter parameter is accepted and does nothing.
            it("reports the computed default at startup with an OTel exporter configured", function () {
                const {otelParams} = otelFileExportParams(jsTestName());
                conn = binary.start(otelParams);

                const defaultValue = getKnob(conn);
                assert.gt(defaultValue, 0);
                assert.eq(defaultValue, getMetric(conn));
            });

            it("reports a --setParameter value at startup with an OTel exporter configured", function () {
                // The listener publishes the override while startup options are applied, before
                // the reset; this checks that the reset does not leave the gauge at zero.
                const startupValue = 96 * 1024 * 1024;
                const {otelParams} = otelFileExportParams(jsTestName());
                conn = binary.start({...otelParams, [kKnob]: startupValue});

                assert.eq(startupValue, getKnob(conn));
                assert.eq(startupValue, getMetric(conn));
            });
        });
    }
});
