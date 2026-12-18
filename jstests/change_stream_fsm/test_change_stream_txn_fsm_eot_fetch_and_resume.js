/**
 * Flavor equivalence: a fetch-one-and-resume reader (count-based) sees the same stream as the
 * continuous reader - one event per cursor open, resuming from that event's token (which is the
 * EOT's token once the EOT has been read). The resume is checked under both EOT modes: the
 * strict one ("required") and the best-effort one ("whenAvailable"). Readers cover every
 * namespace under test; a namespace the walk did not touch compares vacuously.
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
import {ChangeStreamReadingMode} from "jstests/libs/util/change_stream/change_stream_reader.js";
import {
    TXN_TEST_SEED,
    TxnCommandGeneratorCollections,
    buildReaderSpecs,
    chunkConsecutive,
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
import {SequentialPairwiseFetchingTestCase} from "jstests/libs/util/change_stream/change_stream_verifier.js";

// Prebuilt: every namespace under test x each reading flavor. Consecutive specs of a namespace
// share it: the continuous baseline, then one fetch-one-and-resume reader per EOT mode.
const watchMode = fromStringToWatchMode(TestData.watchMode || "collection");
const topology = TestData.topology ?? "rs";
const writerCount = TestData.writers ?? 1;
const params = new TxnCommandGeneratorParams({colls: TxnCommandGeneratorCollections[topology]});

describe("Txn FSM EOT fetch and resume", function () {
    let d;

    before(function () {
        d = startTxnDriver({testName: jsTestName(), topology, params});
        jsTest.log.info("Txn FSM EOT fetch and resume: cluster up", {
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

    it("flavor equivalence: fetch-one-and-resume matches the continuous reader", function () {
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
            {name: "continuous", options: kRequiredReaderOptions},
            {
                name: "foarRequired",
                options: kRequiredReaderOptions,
                readingFlavor: ChangeStreamReadingMode.kFetchOneAndResume,
            },
            {
                name: "foarWhenAvailable",
                options: kWhenAvailableReaderOptions,
                readingFlavor: ChangeStreamReadingMode.kFetchOneAndResume,
            },
        ];
        const readerSpecs = buildReaderSpecs(watchMode, variants, topology);

        writerSpecs.forEach((ws) => d.startWriter(ws));
        readerSpecs.forEach((rs) => d.startReader(rs, writerSpecs));
        d.joinAll();

        // One flavor group per scope: the specs of a scope are consecutive. The
        // continuous reader is the baseline; every fetch-one-and-resume flavor must
        // deliver the same stream as it.
        d.verify(
            chunkConsecutive(readerSpecs, variants.length).flatMap(([continuous, ...foars]) =>
                foars.map(
                    (foar) =>
                        new SequentialPairwiseFetchingTestCase(
                            continuous.instanceName,
                            foar.instanceName,
                        ),
                ),
            ),
            {writerSpecs},
        );
    });
});
