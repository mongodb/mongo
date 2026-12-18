/**
 * Pairwise comparisons only (each side verified against its own — identical — matcher sequence):
 * the two opted-in readers deliver identical streams, and the reader that filters
 * endOfTransaction events out sees the same stream as the opted-out reader; gate off: the
 * kill-switch equivalence plus an explicit EOT scan. Each describe owns its cluster. Readers cover
 * every namespace under test; a namespace
 * the walk did not touch compares vacuously.
 *
 * @tags: [
 *   featureFlagEndOfTransactionChangeEventSynthesis,
 *   incompatible_aubsan,
 *   requires_fcv_91,
 *   tsan_incompatible,
 *   uses_change_streams,
 *   uses_end_of_transaction_events,
 *   uses_transactions,
 * ]
 */
import {after, afterEach, before, describe, it} from "jstests/libs/mochalite.js";
import {fromStringToWatchMode} from "jstests/libs/query/change_stream_util.js";
import {Connector} from "jstests/libs/util/change_stream/change_stream_connector.js";
import {
    TXN_TEST_SEED,
    TxnCommandGeneratorCollections,
    buildReaderSpecs,
    chunkConsecutive,
    kOffReaderOptions,
    kRequiredReaderOptions,
    kRequiredWithEOTFilteredReaderOptions,
    kWhenAvailableReaderOptions,
    startTxnDriver,
    txnModelForTopology,
} from "jstests/libs/util/change_stream/change_stream_txn_utils.js";
import {
    TxnCommandGenerator,
    TxnCommandGeneratorParams,
} from "jstests/libs/util/change_stream/change_stream_txn_command_generator.js";
import {WriterSpecBuilder} from "jstests/libs/util/change_stream/change_stream_writer_spec_builder.js";
import {SequentialPairwiseFetchingTestCase} from "jstests/libs/util/change_stream/change_stream_verifier.js";

// Prebuilt: every namespace under test x the case's reader pair. Consecutive specs share a
// namespace, so the cases chunk the flat lists two at a time.
const watchModeString = TestData.watchMode || "collection";
const watchMode = fromStringToWatchMode(watchModeString);

const topology = TestData.topology ?? "rs";
const writerCount = TestData.writers ?? 1;
const params = new TxnCommandGeneratorParams({colls: TxnCommandGeneratorCollections[topology]});

/** The pairwise case for one namespace's reader tuple. */
const pairwise = ([a, b]) => new SequentialPairwiseFetchingTestCase(a.instanceName, b.instanceName);

describe("Txn FSM EOT comparison", function () {
    const wsb = new WriterSpecBuilder({
        testName: jsTestName(),
        seed: TXN_TEST_SEED,
        generator: new TxnCommandGenerator(TXN_TEST_SEED),
        useSession: true, // txn commands must ride the writer's session
    });

    describe("gate on", function () {
        let d;

        before(function () {
            d = startTxnDriver({testName: jsTestName(), topology, params});
            jsTest.log.info("Txn FSM EOT comparison [gate on]: cluster up", {
                topology,
                watchMode,
                writerCount,
                seed: TXN_TEST_SEED,
            });
        });

        afterEach(function () {
            d?.reset();
        });

        after(function () {
            d?.teardown();
        });

        it("whenAvailable and required deliver identical streams", function () {
            const writerSpecs = Array.from({length: writerCount}, () =>
                wsb.build(txnModelForTopology(topology), params),
            );
            const variants = [
                {name: "whenAvailable", options: kWhenAvailableReaderOptions},
                {name: "required", options: kRequiredReaderOptions},
            ];
            const readerSpecs = buildReaderSpecs(watchMode, variants, topology);

            writerSpecs.forEach((ws) => d.startWriter(ws));
            readerSpecs.forEach((rs) => d.startReader(rs, writerSpecs));
            d.joinAll();

            d.verify(chunkConsecutive(readerSpecs, variants.length).map(pairwise), {writerSpecs});
        });

        it('filtering endOfTransaction out yields same results as showEndOfTransaction: "off"', function () {
            const writerSpecs = Array.from({length: writerCount}, () =>
                wsb.build(txnModelForTopology(topology), params),
            );
            const variants = [
                {name: "filtered", options: kRequiredWithEOTFilteredReaderOptions},
                {name: "off", options: kOffReaderOptions},
            ];
            const readerSpecs = buildReaderSpecs(watchMode, variants, topology);

            writerSpecs.forEach((ws) => d.startWriter(ws));
            readerSpecs.forEach((rs) => d.startReader(rs, writerSpecs));
            d.joinAll();

            d.verify(chunkConsecutive(readerSpecs, variants.length).map(pairwise), {writerSpecs});
        });
    });

    describe("gate off", function () {
        let d;

        before(function () {
            d = startTxnDriver({
                testName: jsTestName(),
                topology,
                params,
                allowEndOfTransaction: false,
            });
            jsTest.log.info("Txn FSM EOT comparison [gate off]: cluster up", {
                topology,
                watchMode,
                writerCount,
                seed: TXN_TEST_SEED,
            });
        });

        afterEach(function () {
            d?.reset();
        });

        after(function () {
            d?.teardown();
        });

        function assertNotEndOfTxnEvent(record) {
            assert.neq(
                record.changeEvent.operationType,
                "endOfTransaction",
                "unexpected end of txn event",
                {record},
            );
        }

        it("gate off: off and whenAvailable capture identical EOT-free streams", function () {
            const writerSpecs = Array.from({length: writerCount}, () =>
                wsb.build(txnModelForTopology(topology), params),
            );
            const variants = [
                {name: "off", options: kOffReaderOptions},
                {name: "whenAvailable", options: kWhenAvailableReaderOptions},
            ];
            const readerSpecs = buildReaderSpecs(watchMode, variants, topology);

            writerSpecs.forEach((ws) => d.startWriter(ws));
            readerSpecs.forEach((rs) => d.startReader(rs, writerSpecs));
            d.joinAll();

            d.verify(chunkConsecutive(readerSpecs, variants.length).map(pairwise), {
                writerSpecs,
            });

            // Ensure no reader delivered EOT event.
            for (const rs of readerSpecs) {
                jsTest.log.info(`Ensuring ${rs.instanceName} did not read EOT events`, {
                    readerSpec: rs,
                });
                Connector.readAllChangeEvents(d.conn(), rs.instanceName).forEach(
                    assertNotEndOfTxnEvent,
                );
            }
        });
    });
});
