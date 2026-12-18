/**
 * Continuous readers over the three 'showEndOfTransaction' opt-in modes, each verified against
 * its own prediction (off EOT-free; the opted-in ones EOT-carrying). This is the feature's
 * primary functional test. Equality BETWEEN the two opted-in readers is the comparison file's
 * job. Readers cover every namespace under test; a namespace the walk did not touch verifies
 * vacuously.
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
import {
    TXN_TEST_SEED,
    TxnCommandGeneratorCollections,
    buildReaderSpecs,
    kOffReaderOptions,
    kRequiredReaderOptions,
    kWhenAvailableReaderOptions,
    startTxnDriver,
    txnModelForTopology,
} from "jstests/libs/util/change_stream/change_stream_txn_utils.js";
import {
    TxnCommandGenerator,
    TxnCommandGeneratorParams,
} from "jstests/libs/util/change_stream/change_stream_txn_command_generator.js";
import {WriterSpecBuilder} from "jstests/libs/util/change_stream/change_stream_writer_spec_builder.js";
import {SingleReaderVerificationTestCase} from "jstests/libs/util/change_stream/change_stream_verifier.js";

// Prebuilt: every namespace under test x each showEndOfTransaction mode.
const watchMode = fromStringToWatchMode(TestData.watchMode || "collection");
const topology = TestData.topology ?? "rs";
const writerCount = TestData.writers ?? 1;
const params = new TxnCommandGeneratorParams({colls: TxnCommandGeneratorCollections[topology]});

describe("Txn FSM EOT continuous (showEndOfTransaction matrix)", function () {
    let d;

    before(function () {
        d = startTxnDriver({testName: jsTestName(), topology, params});
        jsTest.log.info("Txn FSM EOT continuous: cluster up", {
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

    it("each showEndOfTransaction mode delivers exactly its predicted events", function () {
        const wsb = new WriterSpecBuilder({
            testName: jsTestName(),
            seed: TXN_TEST_SEED,
            generator: new TxnCommandGenerator(TXN_TEST_SEED),
            useSession: true,
        });
        const writerSpecs = Array.from({length: writerCount}, () =>
            wsb.build(txnModelForTopology(topology), params),
        );
        const variants = [
            {name: "off", options: kOffReaderOptions},
            {name: "whenAvailable", options: kWhenAvailableReaderOptions},
            {name: "required", options: kRequiredReaderOptions},
        ];
        const readerSpecs = buildReaderSpecs(watchMode, variants, topology);

        writerSpecs.forEach((ws) => d.startWriter(ws));
        readerSpecs.forEach((rs) => d.startReader(rs, writerSpecs));
        d.joinAll();

        d.verify(
            readerSpecs.map((rs) => new SingleReaderVerificationTestCase(rs.instanceName)),
            {writerSpecs},
        );
    });
});
