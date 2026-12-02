/**
 * Generic FSM test driver: owns cluster lifecycle, fixture materialization, runtime
 * server params, thread orchestration, per-run startTime capture, and verification
 * assembly. Model packs provide DATA, never code into this class:
 *
 * - colls: CollectionParams[] — the GENERIC collection placement spec, shared across
 *   test types (sharding DDL, txn, future models): [{ns: {db, coll},
 *   placementShards: [shardId], shardedConfig: null | {shardKey, rangeWidth}}] —
 *   materialized generically (dbs, unsharded collections on their placement shard,
 *   sharded collections presplit per rangeWidth). EMPTY is valid: models whose walks
 *   build their own world (sharding DDL — the walk IS the DDL) pass colls: [] and
 *   create namespaces through their commands; the pack may pre-create anything else
 *   itself via conn().
 * - WriterSpec = {instanceName, commands, seed, useSession} — exactly Writer.run's args.
 * - ReaderSpec = the merged ChangeStreamReader.run config (drain reading modes —
 *   no numberOfEventsToRead; showEndOfTransaction and extraPipelineStages supported).
 * - verify() joins the run's reader specs with the writer commands via the
 *   model-pack's fromEventToMatcher (injected at construction).
 * - onTeardown(fn): packs register extra cleanup (mutator joins, control-DB scrubs).
 *
 * Canonical run order (non-IRS): withBackgroundMutator(() => { startWriter(s)
 * [captures startTime]; startReader(s) [count-based, reading concurrently with the
 * writers]; joinAll() }) → verify(). IRS runs join the writers before removing a
 * shard and then start a drain reader, whose stop condition is an empty getMore
 * batch — a drain reader must start only after the writers finish.
 */
import {kDefaultFromEventToMatcher} from "jstests/libs/util/change_stream/change_stream_event.js";
import {Writer} from "jstests/libs/util/change_stream/change_stream_writer.js";
import {
    BackgroundMutator,
    BackgroundMutatorOpType,
} from "jstests/libs/util/change_stream/change_stream_background_mutator.js";
import {ChangeStreamScope} from "jstests/libs/util/change_stream/change_stream_commands.js";
import {ChangeStreamReader} from "jstests/libs/util/change_stream/change_stream_reader.js";
import {Connector} from "jstests/libs/util/change_stream/change_stream_connector.js";
import {Verifier} from "jstests/libs/util/change_stream/change_stream_verifier.js";
import {
    SingleChangeStreamMatcher,
    MultipleChangeStreamMatcher,
} from "jstests/libs/util/change_stream/change_stream_matcher.js";
import {
    getNextClusterTime,
    getClusterTime,
    removeShardFromCluster,
} from "jstests/libs/query/change_stream_util.js";
import {ReplSetTest} from "jstests/libs/replsettest.js";
import {ShardingTest} from "jstests/libs/shardingtest.js";

class FSMTestDriver {
    constructor({testName, fromEventToMatcher = kDefaultFromEventToMatcher}) {
        Object.assign(this, {
            testName,
            fromEventToMatcher,
            cluster: null,
            sharded: false,
            startTime: null,
            readerSpecs: [],
            runCount: 0,
            teardownSteps: [],
        });
    }

    setupReplicaSet({colls = [], setParameters = {}, nodes = 1} = {}) {
        this.sharded = false;
        this.cluster = new ReplSetTest({name: this.testName, nodes});
        // The params ride startSet's START options, which apply to every node.
        // (ReplSetTest's `nodeOptions` is keyed per node — "n0", "n1", ... — so a
        // shared object passed there is silently ignored.)
        this.cluster.startSet({setParameter: setParameters});
        this.cluster.initiate();
        this._materializeFixture(colls);
        return this;
    }

    setupShardedCluster({
        colls = [],
        mongodSetParameters = {},
        mongosSetParameters = null,
        shards = 3,
        nodesPerShard = 1,
        mongos = 1,
        configShard = false,
    } = {}) {
        this.sharded = true;
        // Some parameters are mongod-only (e.g. transactionLifetimeLimitSeconds):
        // passing them to mongos fails its startup. Callers provide the mongos
        // subset; by default mongos gets the same set (valid for flag-only sets).
        const mongosParams = mongosSetParameters ?? mongodSetParameters;
        // ReplSetTest force-disables periodic noops in fixtures. On a sharded cluster an
        // idle shard oplog means its change-stream cursor never wakes, so a statement
        // event held by the shard-side unwind is never flushed to the router merge. Keep
        // every shard's oplog advancing so buffered events surface.
        const shardParams = {
            ...mongodSetParameters,
            writePeriodicNoops: true,
            periodicNoopIntervalSecs: 1,
        };
        this.cluster = new ShardingTest({
            shards,
            configShard,
            rs: {nodes: nodesPerShard, setParameter: shardParams}, // shard mongods
            mongos: [...Array(mongos)].map(() => ({setParameter: mongosParams})),
            other: {
                enableBalancer: false,
                // The config server's oplog feeds the config-DB change events
                // (movePrimary, reshardCollection, ...); keep it fresh too.
                configOptions: {
                    setParameter: {
                        writePeriodicNoops: true,
                        periodicNoopIntervalSecs: 1,
                    },
                },
            },
        });
        this.cluster.stopBalancer();
        this._materializeFixture(colls);
        return this;
    }

    conn() {
        return this.sharded ? this.cluster.s : this.cluster.getPrimary();
    }

    /**
     * The shard documents from listShards (the walk generator's shardSet entries).
     */
    getShards() {
        assert(this.sharded, "getShards() requires a sharded cluster");
        return assert.commandWorked(this.conn().adminCommand({listShards: 1})).shards;
    }

    /**
     * Topology change for the ignoreRemovedShards variants: move all databases and chunks
     * off one randomly chosen shard, then remove it from the cluster. The balancer must be
     * off (it is) — removeShard's automatic draining relies on it. Callers verify with
     * allowSkips afterwards, since events held only by the removed shard may be lost.
     * @returns {Object} The removed shard document (from listShards).
     */
    removeRandomShard() {
        assert(this.sharded, "removeRandomShard() requires a sharded cluster");
        // The config shard (configShard variants) leaves the cluster via
        // transitionToDedicatedConfigServer — a different scenario than the IRS
        // coverage intends; only data shards are removal candidates here.
        const shards = this.getShards().filter((s) => s._id !== "config");
        assert.gte(shards.length, 2, "Need at least 2 data shards to remove one");
        const shard = shards[Random.randInt(shards.length)];
        jsTest.log.info("FSM removing a random shard", {
            shardId: shard._id,
            totalShards: shards.length,
        });
        // Enables the balancer around the removal, so the shard drains before it leaves.
        removeShardFromCluster(this.cluster, shard._id);
        return shard;
    }

    /**
     * Spawns one writer thread; the FIRST call of a run captures the run's tail
     * point (startTime) — every reader of the run tails from it.
     */
    startWriter(writerSpec) {
        if (this.startTime === null) {
            // Start strictly AFTER everything committed so far (the fixture's last create
            // included): 'startAtOperationTime' is INCLUSIVE, so a cluster time equal to the
            // fixture's last oplog entry would replay that entry's event to cluster-scope
            // readers — an event the prediction does not contain.
            this.startTime = getNextClusterTime(getClusterTime(this.conn().getDB("admin")));
        }
        Writer.run(this.conn(), writerSpec.instanceName, writerSpec.commands, writerSpec.seed, {
            useSession: writerSpec.useSession,
        });
    }

    /**
     * Runs `fn` with the BackgroundMutator active (a no-op when the suite hasn't enabled
     * it via TestData.enableBgMutator). The mutator flips FCV and resets placement history
     * while the run's writers and readers execute together, and is stopped when `fn`
     * returns or throws.
     *
     * `bgMutatorOpts` overrides the defaults (seed, ops, delays, downgradeFCV,
     * oldBinaryVersion for FlipBinary, instanceName).
     *
     * Writers and readers do not have to be joined inside `fn` — verify() waits for the
     * readers — but joining there keeps the mutator's lifetime bounded by the run.
     */
    withBackgroundMutator(fn, bgMutatorOpts = {}) {
        if (!TestData.enableBgMutator) {
            return fn();
        }
        assert(this.sharded, "withBackgroundMutator() requires a sharded cluster");
        // The seed belongs to the test's model pack (each pack defines its own
        // TEST_SEED), so the caller supplies it.
        assert(
            bgMutatorOpts.seed !== undefined,
            "withBackgroundMutator() requires bgMutatorOpts.seed",
        );
        BackgroundMutator.run(this.conn(), {
            ops: [BackgroundMutatorOpType.ResetPlacementHistory, BackgroundMutatorOpType.FlipFCV],
            shardingTest: this.cluster,
            ...bgMutatorOpts,
            instanceName: bgMutatorOpts.instanceName ?? `bgmutator_${this.testName}`,
        });
        try {
            return fn();
        } finally {
            // join() notifies the mutator to stop and joins its thread.
            BackgroundMutator.join();
        }
    }

    /**
     * Spawns one reader thread, tailing from the run's captured startTime.
     *
     * When `writerSpecs` are provided, the reader's numberOfEventsToRead is derived
     * from the same prediction verify() uses: the reader then reads exactly that many
     * events, blocking for each — the only truncation-proof stop condition. (Drain
     * modes stop on an empty getMore, which races the visibility of the writers'
     * just-committed transaction events.)
     */
    startReader(readerSpec, writerSpecs = null) {
        assert(
            this.startTime !== null,
            "startWriter() must come first — readers tail from its captured startTime",
        );
        const config = {...readerSpec, startAtClusterTime: this.startTime};
        if (writerSpecs !== null) {
            config.numberOfEventsToRead = this.expectedEventCount(writerSpecs, config);
            // On-mismatch diagnostics: the verifier dumps this trace next to the failure.
            config.debugCommandTrace = this._commandTrace(writerSpecs, config);
        }
        this.readerSpecs.push(config);
        ChangeStreamReader.run(this.conn(), config);
    }

    /**
     * Total expected events for one reader, from the prediction (see verify()). Public:
     * tests use it to assert a generated walk actually exercises their watched scope.
     */
    expectedEventCount(writerSpecs, config) {
        return this._matcherFor(writerSpecs, config).getTotalCount();
    }

    /**
     * One matcher arm per writer, from the model's own prediction. The commands already
     * filter by the reader's scope (a collection watcher ignores another writer's
     * namespace); the reader itself resumes past an invalidate (startAfter), so the full
     * walk stays expected.
     */
    _matcherFor(writerSpecs, config) {
        const scope = ChangeStreamScope.fromReaderConfig(config);
        const arms = writerSpecs.map((ws) =>
            ws.commands
                .flatMap((cmd) => cmd.getChangeEvents(scope))
                .map((element) => this.fromEventToMatcher(element, config)),
        );
        return arms.length === 1
            ? new SingleChangeStreamMatcher(arms[0])
            : new MultipleChangeStreamMatcher(
                  arms.map((arm) => new SingleChangeStreamMatcher(arm)),
              );
    }

    /**
     * The commands behind the prediction, one entry per command, for on-mismatch
     * diagnostics (the verifier prints it alongside the expected/actual streams).
     */
    _commandTrace(writerSpecs, config) {
        const scope = ChangeStreamScope.fromReaderConfig(config);
        return writerSpecs.flatMap((ws) =>
            ws.commands.map((cmd, i) => ({
                cmdIndex: i,
                cmdName: cmd.constructor.name,
                events: cmd.getChangeEvents(scope).map((e) => e.operationType),
                ctx: cmd.collectionCtx ?? null,
                shardSet: Array.isArray(cmd.shardSet) ? cmd.shardSet.map((shard) => shard._id) : [],
                primaryShard: cmd.primaryShard ? cmd.primaryShard._id : null,
                targetShardKey: cmd.targetShardKey ?? null,
                source: ws.instanceName,
            })),
        );
    }

    /**
     * Assembles the merged Verifier.run contract. The predicted stream (commands →
     * getChangeEvents, already scope-filtered) converts 1:1 into matchers via the
     * injected fromEventToMatcher. Clears the run state afterwards.
     */
    verify(testCases, {writerSpecs, extras = {}} = {}) {
        assert(this.startTime !== null, "Nothing to verify — no run started");
        assert(testCases?.length, "verify() requires an explicit, non-empty testCases list");
        const matcherSpecsByInstance = {};
        for (const rc of this.readerSpecs) {
            matcherSpecsByInstance[rc.instanceName] = this._matcherFor(writerSpecs, rc);
        }
        try {
            new Verifier().run(
                this.conn(),
                {
                    instanceName: `${this.testName}_verifier_${this.runCount++}`,
                    changeStreamReaderConfigs: Object.fromEntries(
                        this.readerSpecs.map((rc) => [rc.instanceName, rc]),
                    ),
                    matcherSpecsByInstance,
                    // PrefixReadTestCase needs oplog access: shard primaries on a sharded
                    // cluster; on a replica set the (single) primary's oplog is the source.
                    shardConnections: this.sharded ? this.getShardPrimaries() : [this.conn()],
                    ...extras,
                },
                testCases,
            );
        } finally {
            // Always clear the run state — a failed verify() must not leak its tail
            // point (and readers) into the next run's capture.
            this.readerSpecs = [];
            this.startTime = null;
        }
    }

    /** afterEach safety net: a failed it() must not poison the next run. */
    joinAll() {
        Writer.joinAll();
        BackgroundMutator.join();
        ChangeStreamReader.joinAll();
    }

    /**
     * Starts a new run on this driver: joins any straggler threads, drops the control database
     * (recorded change events + notifications of previous runs), and clears the per-run startTime.
     *
     * Call it when one driver serves several runs — e.g. wired as `afterEach(() => d?.reset())`
     * in test files whose its reuse instance names: the recorded events of one run must not
     * resurface in the next run's readAllChangeEvents(). A failed it() is caught by the same
     * afterEach: stragglers are joined and state dies with the test that created it.
     */
    reset() {
        this.joinAll();
        Connector.cleanupAll(this.conn());
        this.startTime = null;
    }

    /** Packs register extra cleanup here (mutator joins, control-DB scrubs). */
    onTeardown(fn) {
        this.teardownSteps.push(fn);
    }

    /** after(): resilient — every step attempted, all errors reported together. */
    teardown() {
        const errors = [];
        for (const step of [
            () => Writer.joinAll(),
            () => ChangeStreamReader.joinAll(),
            ...this.teardownSteps,
            () => Connector.cleanupAll(this.conn()),
            () => (this.sharded ? this.cluster.stop() : this.cluster.stopSet()),
        ]) {
            try {
                step();
            } catch (e) {
                errors.push(e);
            }
        }
        if (errors.length > 0) {
            throw new Error(
                tojson({
                    error: "FSMTestDriver teardown failed",
                    failures: errors.map((e) => e.toString()),
                }),
            );
        }
    }

    getShardPrimaries() {
        assert(this.sharded, "getShardPrimaries() requires a sharded cluster");
        // listShards is the authority on current cluster membership: it excludes
        // removed shards, and it reflects the config shard (which is a data shard in
        // configShard mode). Resolve each shard's replica set by name and take that
        // set's primary, rather than assuming rs0..rsN is the shard list.
        const shards = assert.commandWorked(this.conn().adminCommand({listShards: 1})).shards;
        const primaries = [];
        for (const shard of shards) {
            const setName = shard.host.split("/")[0];
            const idx = this.cluster._shardReplSetToIndex[setName];
            assert(idx !== undefined, `unknown replica set for shard ${shard._id}`, {shard});
            primaries.push(this.cluster[`rs${idx}`].getPrimary());
        }
        return primaries;
    }

    _materializeFixture(colls) {
        // A world entry with ns.coll === null materializes the DATABASE only (the
        // start state of a DDL walk that creates its own collections); otherwise the
        // database comes along with its collection.
        const dbs = [...new Set(colls.map((c) => c.ns.db))];
        if (this.sharded) {
            for (const db of dbs) {
                // Drop first: enableSharding is then idempotent and the primary shard
                // is reassigned from scratch.
                this.conn().getDB(db).dropDatabase();
                assert.commandWorked(this.conn().adminCommand({enableSharding: db}));
            }
        }

        // The world spec's shard ids are abstract labels; the cluster's shards have
        // generated names. Map them by order of first appearance in the spec (which is
        // also the order the generator uses for its presplit ranges).
        const shardMap = new Map();
        if (this.sharded) {
            const realShards = assert
                .commandWorked(this.conn().adminCommand({listShards: 1}))
                .shards.map((shard) => shard._id);
            for (const coll of colls) {
                for (const abstractId of coll.placementShards ?? []) {
                    if (!shardMap.has(abstractId)) {
                        shardMap.set(abstractId, realShards[shardMap.size]);
                    }
                }
            }
        }
        const realShard = (abstractId) => (this.sharded ? shardMap.get(abstractId) : abstractId);

        for (const coll of colls) {
            if (coll.ns.coll === null) {
                // Db-only entry: materialized by the enableSharding loop above.
                continue;
            }
            if (coll.shardedConfig === null) {
                this._createUnshardedColl(coll, realShard);
            } else {
                this._createShardedColl(coll, realShard);
            }
        }
    }

    _createUnshardedColl(coll, realShard) {
        if (this.sharded) {
            assert.commandWorked(
                this.conn()
                    .getDB(coll.ns.db)
                    .runCommand({
                        createUnsplittableCollection: coll.ns.coll,
                        dataShard: realShard(coll.placementShards[0]),
                    }),
            );
        } else {
            assert.commandWorked(this.conn().getDB(coll.ns.db).createCollection(coll.ns.coll));
        }
    }

    _createShardedColl(coll, realShard) {
        assert(this.sharded, `Cannot shard ${coll.ns.db}.${coll.ns.coll} on a replica set`);
        const ns = `${coll.ns.db}.${coll.ns.coll}`;
        const shards = coll.placementShards;
        const realShards = shards.map(realShard);
        assert.commandWorked(this.conn().getDB(coll.ns.db).runCommand({create: coll.ns.coll}));
        assert.commandWorked(
            this.conn()
                .getDB(coll.ns.db)
                .runCommand({
                    createIndexes: coll.ns.coll,
                    indexes: [{key: coll.shardedConfig.shardKey, name: "shard_key"}],
                }),
        );
        assert.commandWorked(
            this.conn().adminCommand({shardCollection: ns, key: coll.shardedConfig.shardKey}),
        );
        // Presplit: shard i owns [i*W, (i+1)*W) — placement by construction, no config
        // reads later (the generator's per-shard data ranges match these boundaries).
        for (let i = 1; i < shards.length; i++) {
            const field = Object.keys(coll.shardedConfig.shardKey)[0];
            assert.commandWorked(
                this.conn().adminCommand({
                    split: ns,
                    middle: {[field]: i * coll.shardedConfig.rangeWidth},
                }),
            );
        }
        const uuid = this.conn().getDB("config").collections.findOne({_id: ns}).uuid;
        const chunks = this.conn().getDB("config").chunks.find({uuid}).sort({min: 1}).toArray();
        assert.eq(
            chunks.length,
            shards.length,
            "Presplit must yield one chunk per placement shard",
        );
        for (let i = 0; i < realShards.length; i++) {
            if (chunks[i].shard !== realShards[i]) {
                assert.commandWorked(
                    this.conn().adminCommand({
                        moveChunk: ns,
                        bounds: [chunks[i].min, chunks[i].max],
                        to: realShards[i],
                        _waitForDelete: true,
                    }),
                );
            }
        }
    }
}

export {FSMTestDriver};
