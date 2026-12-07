/**
 * The txn model pack: the txn world's STATIC collection placement spec + the
 * model-graph selection, plus the shared reader/writer plumbing the txn FSM E2E
 * tests bind once per file. The world spec is consumed twice — the FSMTestDriver's
 * setup materializes it physically, and the walk resolves each transition to a
 * concrete collection/shard against it — so it is built once and shared.
 */
import {ChangeStreamWatchMode} from "jstests/libs/query/change_stream_util.js";
import {FSMTestDriver} from "jstests/libs/util/change_stream/change_stream_fsm_test_driver.js";
import {ReaderSpecBuilder} from "jstests/libs/util/change_stream/change_stream_reader_spec_builder.js";
import {ChangeStreamReadingMode} from "jstests/libs/util/change_stream/change_stream_reader.js";
import {makeMatchersFor} from "jstests/libs/util/change_stream/change_stream_matcher_factory.js";
import {
    TxnModelReplicaSet,
    TxnModelShardedCluster,
} from "jstests/libs/util/change_stream/change_stream_txn_test_model.js";

export const TXN_DB1 = "txn_fsm_db1";
export const TXN_DB2 = "txn_fsm_db2";

/**
 * The per-reader OPTIONS the txn FSM tests compose over each scope under test. The EOT-mode
 * options follow the showEndOfTransaction option; the flavor options the reading mode. The scope
 * (dbName/collName) comes from getAllNamespacesUnderTest, so nothing here is bound to collTxn.
 */
export const kOffReaderOptions = {showEndOfTransaction: "off"};
export const kWhenAvailableReaderOptions = {showEndOfTransaction: "whenAvailable"};
export const kRequiredReaderOptions = {showEndOfTransaction: "required"};
export const kRequiredWithEOTFilteredReaderOptions = {
    showEndOfTransaction: "required",
    excludeOperationTypes: ["endOfTransaction"],
};

/** One seed per run, logged once at import so runs are reproducible via --shellSeed. */
export const TXN_TEST_SEED = TestData.seed ?? Date.now();
jsTest.log.info("Txn FSM seed", {TXN_TEST_SEED});

/**
 * Builds the placement spec for one topology (CollectionParams[]). Two unsharded
 * collections per (db, shard) so a NEW_COLL_SAME_DB_SAME_SHARD upgrade always finds
 * an untouched candidate; on a sharded cluster the pool also holds collTxn, the
 * dedicated SHARDED collection (the replica-set graph has no sharded-collection edge,
 * so there it would be just another unsharded collection).
 */
function makeColls(shardIds, {sharded}) {
    const colls = [];
    if (sharded) {
        colls.push({
            ns: {db: TXN_DB1, coll: "collTxn"},
            placementShards: [...shardIds],
            shardedConfig: {shardKey: {data: 1}, rangeWidth: 100000},
        });
    }
    for (const [tag, dbName] of [
        ["D1", TXN_DB1],
        ["D2", TXN_DB2],
    ]) {
        shardIds.forEach((shardId, i) => {
            for (const suffix of ["a", "b"]) {
                colls.push({
                    ns: {db: dbName, coll: `coll${tag}_s${i}_${suffix}`},
                    placementShards: [shardId],
                    shardedConfig: null,
                });
            }
        });
    }
    return colls;
}

/** The txn world spec per topology — constructed directly into TxnCommandGeneratorParams. */
export const TxnCommandGeneratorCollections = {
    rs: makeColls(["rs0"], {sharded: false}),
    sharded: makeColls(["s0", "s1", "s2"], {sharded: true}),
};

/** The txn model graph for one topology (consumed by TxnCommandGenerator.generateCommands). */
export function txnModelForTopology(topology) {
    return topology === "sharded" ? new TxnModelShardedCluster() : new TxnModelReplicaSet();
}

/**
 * The scopes under test, per watch mode: collection -> one entry per world collection of the
 * run's topology; database -> one per world db; cluster -> a single cluster-wide scope. The scope
 * fields follow ChangeStreamScope: a database scope has no collection, a cluster scope has
 * neither (the reader opens a cluster-wide stream on "admin" itself).
 */
export function getAllNamespacesUnderTest(watchMode, topology) {
    if (watchMode === ChangeStreamWatchMode.kCluster) {
        return [{dbName: null, collName: null}];
    }
    if (watchMode === ChangeStreamWatchMode.kDb) {
        return [TXN_DB1, TXN_DB2].map((dbName) => ({dbName, collName: null}));
    }
    return TxnCommandGeneratorCollections[topology].map((c) => ({
        dbName: c.ns.db,
        collName: c.ns.coll,
    }));
}

/**
 * The instance-name suffix that tells the scopes' readers apart: the namespace in collection
 * mode, the database in database mode, nothing in cluster mode (one scope, one reader per
 * variant).
 */
function scopeSuffix(watchMode, dbName, collName) {
    if (watchMode === ChangeStreamWatchMode.kCluster) {
        return "";
    }
    if (watchMode === ChangeStreamWatchMode.kDb) {
        return `_${dbName}`;
    }
    return `_${dbName}_${collName}`;
}

/**
 * Prebuilt reader specs: every scope under test x the {name, options} variants. Consecutive
 * specs (variants.length at a time) share a scope. Instance names derive from
 * `reader_<name><scope suffix>`.
 */
export function buildReaderSpecs(watchMode, variants, topology) {
    return getAllNamespacesUnderTest(watchMode, topology).flatMap(({dbName, collName}) =>
        variants.map(({name, options, readingFlavor = ChangeStreamReadingMode.kContinuous}) => {
            const rsb = new ReaderSpecBuilder({
                watchMode,
                dbName,
                collName,
                readingFlavor,
            });
            return rsb.build({
                instanceName: `reader_${name}${scopeSuffix(watchMode, dbName, collName)}`,
                batchSize: 1,
                ...options,
            });
        }),
    );
}

/**
 * Chunks the scope-major `readerSpecs` into consecutive groups of `groupSize` — one group per
 * scope, since buildReaderSpecs emits a scope's variants consecutively. The group size must
 * therefore equal the number of variants the specs were built from.
 */
export function chunkConsecutive(readerSpecs, groupSize) {
    const groups = [];
    for (let i = 0; i < readerSpecs.length; i += groupSize) {
        groups.push(readerSpecs.slice(i, i + groupSize));
    }
    return groups;
}

/**
 * Constructs the driver and brings up the cluster for one gate state of the txn FSM tests —
 * the one setup sequence every txn FSM E2E file shares.
 */
export function startTxnDriver({testName, topology, params, allowEndOfTransaction = true}) {
    const d = new FSMTestDriver({
        testName,
        fromEventToMatcher: makeMatchersFor({allowEndOfTransaction}),
    });
    const gate = allowEndOfTransaction ? {} : {allowEndOfTransaction: false};
    const setParameters = {
        featureFlagEndOfTransactionChangeEventSynthesis: true,
        transactionLifetimeLimitSeconds: 600, // a server-aborted txn would break predictions
        ...gate,
    };
    if (topology === "sharded") {
        d.setupShardedCluster({
            colls: params.colls,
            mongodSetParameters: setParameters,
            mongosSetParameters: {featureFlagEndOfTransactionChangeEventSynthesis: true, ...gate},
            configSetParameters: setParameters,
        });
    } else {
        d.setupReplicaSet({colls: params.colls, setParameters});
    }
    return d;
}
