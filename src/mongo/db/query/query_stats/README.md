# Query Stats

This directory is the home of the infrastructure related to recording runtime query statistics for
the database. It is not to be confused with `src/mongo/db/query/compiler/stats/` which is the home
of the logic for computing and maintaining statistics about a collection or index's data
distribution - for use by the query planner.

The system will collect metrics for each query execution, and the results will be aggregated in a
structure called the [`QueryStatsStore`](#querystatsstore) upon completion of each successful
execution. Metrics will be aggregated according to an abstracted version of the query known as the
query stats key and will be collected on any mongod or mongos process for which they are configured,
including primaries and secondaries.

## QueryStatsStore

At the center of everything here is the [`QueryStatsStore`][query stats store], which is a
partitioned hash table that maps the hash of a [Query Stats Key](#glossary) (also known as the
_Query Stats Store Key_) to some metrics about how often each one occurs.

### Computing the Query Stats Store Key

A query stats store key contains various dimensions that distinctify a specific query. One main
attribute to the query stats store key, is the query shape (`query_shape::Shape`). For example, if
the client does this:

```js
db.example.findOne({x: 24});
db.example.findOne({x: 53});
```

then the `QueryStatsStore` should contain an entry for a single query shape which would record 2
executions and some related statistics (see [`QueryStatsEntry`](query_stats_entry.h) for details).

For more information on query shape and the overlap here, see [query shape
disambiguation][disambiguation] and [query shape docs][query shape].

The query stats store has _more_ dimensions (i.e. more granularity) to group incoming queries than
just the query shape. For example, these queries would all three have the same shape but the first
would have a different query stats store entry from the other two:

```js
db.example.find({x: 55});
db.example.find({x: 55}).batchSize(2);
db.example.find({x: 55}).batchSize(3);
```

There are two distinct query stats store entries here - both the examples which include the batch
size will be treated separately from the example which does not specify a batch size.

#### Engineering Considerations

The dimensions considered will depend on the command, but can generally be found in the
[`Key`](key.h) interface, which will generate the query stats store keys by which we accumulate
statistics. As one example, you can find the [`FindKey`](find_key.h) which will include all the
things tracked in the `FindCmdQueryStatsStoreKeyComponents` (including `batchSize` shown in this
example).

Write commands use a single templated key class, [`WriteKey<Request>`](write_key.h), which wraps the
base `Key` class and adds `WriteCmdComponents` for write-specific dimensions (`ordered` and
`bypassDocumentValidation`). The three concrete types — `UpdateKey`, `InsertKey`, and `DeleteKey` —
are type aliases for `WriteKey<UpdateCommandRequest>`, `WriteKey<InsertCommandRequest>`, and
`WriteKey<DeleteCommandRequest>` respectively. See [Write Commands](#write-commands) below for how
these keys are registered.

#### `isInternal`

The key includes an `isInternal` field, present only when `true`, so consumers can filter out
server-owned work with `{"key.isInternal": {$ne: true}}`. Keys of other operations are unchanged.

An operation is internal when it performs work owned by a server subsystem (e.g. resharding, chunk
migration) rather than executing a client's command. What matters is whose work it is, not who
triggered it: cloning started by a user's `reshardCollection` is internal; the per-shard requests
mongos sends to execute a user's command are not. As a test, ask whether the work would continue if
the client disconnected (subsystem-owned, so internal) or is part of executing the client's request
(not internal). By this test, the two-phase write without shard key, targeted shard requests,
`$lookup` sub-reads and retryable-write internal transactions are not internal.

The field reflects the [`isInternalOperation`](../../stats/internal_operation.h) operation
decoration. It is never inferred from connection state; the subsystem sets it explicitly with
`markInternalOperation(opCtx)` at the root of its work. DBDirectClient sub-operations share the
opCtx and so inherit it. The egress metadata hook forwards it to remote commands as the
`isInternalOperation` generic argument once FCV reaches the version that enables
`featureFlagInternalOperationOrigin`, and the receiving node accepts it only from internally
authorized clients. Work that is not stamped, or whose flag is lost on a path without the egress
hook, is reported as not internal: the field can miss internal work but never marks a client's
command as internal.

### Query Stats Store Cache Size

The size of the`QueryStatsStore` can be set by the server parameter
[`internalQueryStatsCacheSize`](#server-parameters), and the partitions will be created based off
that. See [`queryStatsStoreManagerRegisterer`][partition calculation comment] for more details about
how the number of partitions and their size is determined; Each partition is an LRU cache,
therefore, if adding a new entry to the partition makes it go over its size limit, the least
recently used entries will be evicted to drop below the max size. Eviction will be tracked in the
new [server status metrics](#server-status-metrics) for queryStats.

### The KeyHash Index

`$queryStats` output includes a `keyHash` field: the base64 SHA256 of the representative query stats
key. We call this the _user-visible hash_. It is distinct from the store key the `QueryStatsStore`
is keyed and partitioned by, so a `$match` on `keyHash` cannot look an entry up directly.

The `KeyHashIndex` closes that gap by mapping each user-visible hash to the store key(s) indexed
under it. A `$match` on `keyHash` for `$eq` or `$in` then resolves each requested hash to its store
keys and reads only those entries instead of scanning the store.

`insertQueryStatsEntry()` is the entry point for inserting into the store and index. Both operations
are done under the same partition lock. When the index is maintained, the entry also caches its
user-visible hash (computed once on the write path), so `$queryStats` output and index erasure reuse
it. Otherwise, no hash is computed on the write path and `$queryStats` computes it lazily on read.
The eviction listener (`onEvict`) erases mappings as entries leave. including when `resetSize()`
shrinks the store. Thus, every live entry has exactly one mapping and no stale mapping can survive.
The index's memory is therefore bounded by the number of live entries.

The `keyHash` index is maintained only when `internalQueryStatsMatchPushdownOptimizationEnabled` is
enabled. The knob is startup-only, so the decision is fixed when the store is constructed. When it
is disabled, the index stays empty and lookups fall back to scanning the store.

## Metric Collection

At a high level, when a query is run and collection of query stats is enabled, during planning we
call [`registerRequest`][register request] in which the query stats store key will be generated
based on the query's shape and the various other dimensions. The key will always be serialized and
stored on the `opDebug`. For commands that support `getMore`s, it will also be stored on the cursor,
so that we can continue to aggregate the operation's metrics until it is complete.

Once the query execution is fully complete, [`writeQueryStats`][write query stats] will be called
and will either retrieve the entry for the key from the store if it exists and update it, or create
a new one and add it to the store. See more details in the [comments][write query stats comments].

### Adding New Metrics

When adding a new metric to Query Stats, follow these steps to ensure the metric is valuable,
performant, and maintainable.

#### 1. Define Clear Value Proposition

Before implementing, ask yourself:

- What specific insight does this metric provide that isn't already available?
- Is this metric actionable for users (user observability, TSEs, and perf engineers)?
- Does this metric help diagnose performance issues, understand workload patterns, or optimize query
  planning?
- Can it be derived from existing metrics through simple calculations? (If yes, reconsider.)

#### 2. Define the Metric in `QueryStatsEntry`

Add the metric to the appropriate section of [`QueryStatsEntry`](query_stats_entry.h) using the
appropriate `AggregatedMetric` type (e.g., `AggregatedMetric<uint64_t>` for counters or derived
values like rate). Follow the existing patterns for organization if applicable (e.g., cursor stats,
query execution stats, planner stats, write stats).

#### 3. Connect new Metric all the way to `OpDebug::AdditiveMetrics`

- Add the metric to [`OpDebug::AdditiveMetrics`](../../op_debug.cpp) and
  `OpDebug::AdditiveMetrics::add` to capture raw values during execution.
- Add a corresponding field to [`QueryStatsSnapshot`](query_stats.h) to transport the value.
- Update [`query_stats::captureMetrics()`](query_stats.cpp) to extract and transform the metric from
  `OpDebug::AdditiveMetrics` into the snapshot.

If you need to propagate a metric from mongod to mongos, then define:

- In the cursor response [`cursor_response.idl`](../client_cursor/cursor_response.idl), add your
  metric field to the `CursorMetrics` struct and let IDL codegen generate the
  serialization/deserialization BSON logic. Ensure the field is optional so older clients/routers
  can ignore it gracefully.
- Define the shard aggregation logic for the metric in
  [`data_bearing_node_metrics.h`](data_bearing_node_metrics.h) under `DataBearingNodeMetrics::add()`
  and `DataBearingNodeMetrics::aggregateCursorMetrics()`, alongside
  `OpDebug::AdditiveMetrics::aggregateCursorMetrics()` and `OpDebug::getCursorMetrics()`. Use these
  aggregation semantics: addition for totals (e.g., `docsExamined`), maximum for maximums (e.g.,
  `maxAcquisitionDelinquency`), OR for boolean flags (e.g., `hasSortStage`), and AND for
  conjunctions (e.g., `fromPlanCache`).

#### 4. Instrument with the Query Lifecycle

Determine where in the query execution path the metric should be set in `OpDebug::AdditiveMetrics`
by getting the `OpDebug` member of `CurOp`:

- Identify the appropriate point where the metric value is available (i.e., during planning,
  execution, or on cursor operations). Avoid setting it multiple times.
- Metrics collection occurs in the hot path of query execution and must add negligible CPU and
  memory cost.

#### 5. Add Regression Tests

- Test collection accuracy in isolation (ensure values are captured correctly)
- Verify aggregation correctness with edge cases (zero values, overflow, boundary conditions, etc.)
- Validate metrics appear correctly in `$queryStats` output.
- Test in sharded clusters to verify proper flow from shards to router and correct aggregation.
- Determine which benchmarks could be impacted (i.e., query latency, throughput, resource
  utilization). If the metric is recorded only once during the query's lifetime, the performance
  impact should be minimal and further validation may not be necessary. Ensure benchmarks are run
  with query stats sampling enabled.

If you have any questions, feel free to contact `#query-integration-observability` Slack channel.

### Data-bearing Node Metrics

Some metrics are only known to data-bearing nodes. When a query is selected for query stats
gathering in a sharded cluster, the router requests that the shards gather those metrics and include
them in cursor responses by setting the `includeQueryStatsMetrics` field to `true` in requests it
makes to the shards. The router then aggregates the metrics received from the shards into its own
query stats store. In executing such a query, the local shard may need to send further queries to
other (foreign) shards. In such cases, the local shard forwards the `includeQueryStatsMetrics` field
to the foreign shard(s). The local shard then aggregates the metrics it receives into those it
includes in its response.

### Metrics Reference

The following table summarizes all query stats metrics. Some metrics computed on the router are
rolled up from the shards, and some are computed locally. The "Router Notes" column clarifies how
the metric is computed.

| Metric                                                         | Description                                                                                                                                                                 | Router Notes                                                                                              |
| -------------------------------------------------------------- | --------------------------------------------------------------------------------------------------------------------------------------------------------------------------- | --------------------------------------------------------------------------------------------------------- |
| **General Metrics**                                            |                                                                                                                                                                             |                                                                                                           |
| `firstSeenTimestamp`                                           | Timestamp for when this query shape was added to the store                                                                                                                  | First seen timestamp on router                                                                            |
| `latestSeenTimestamp`                                          | Timestamp for the latest time this query shape was seen                                                                                                                     | Latest seen timestamp on router                                                                           |
| `lastExecutionMicros`                                          | Last execution time in microseconds                                                                                                                                         | Execution time on router; for writes, sum of execution time of all ops in client batch                    |
| `execCount`                                                    | Number of query executions                                                                                                                                                  | Number of executions on router                                                                            |
| `totalExecMicros`                                              | Total execution time (including getMores)                                                                                                                                   | Router-only (from local `executionTime`); for writes, sum of execution time of all ops in client batch    |
| `workingTimeMillis`                                            | Active execution time (not blocked)                                                                                                                                         | Summed from shards and router (`clusterWorkingTime`)                                                      |
| `cpuNanos`                                                     | CPU time consumed                                                                                                                                                           | Summed from shards and router                                                                             |
| **Cursor Metrics** (`cursor`)                                  |                                                                                                                                                                             |                                                                                                           |
| `cursor.firstResponseExecMicros`                               | Execution time for first batch only                                                                                                                                         | Router-only (local `executionTime` at first batch; writes always produce just one "batch")                |
| **Query Execution Metrics** (`queryExec`)                      |                                                                                                                                                                             |                                                                                                           |
| `queryExec.docsReturned`                                       | Number of documents returned (including getMores)                                                                                                                           | Router-only (`nreturned` from local OpDebug); for writes, this is always zero                             |
| `queryExec.keysExamined`                                       | Number of index keys examined                                                                                                                                               | Summed from shards via `DataBearingNodeMetrics`                                                           |
| `queryExec.docsExamined`                                       | Number of documents examined                                                                                                                                                | Summed from shards via `DataBearingNodeMetrics`                                                           |
| `queryExec.bytesRead`                                          | Number of bytes read from storage                                                                                                                                           | Summed from shards via `DataBearingNodeMetrics`                                                           |
| `queryExec.readTimeMicros`                                     | Time spent reading from storage                                                                                                                                             | Summed from shards via `DataBearingNodeMetrics`; same for writes (relevant for updates/deletes that read) |
| `queryExec.delinquentAcquisitions`                             | Slow lock acquisitions count                                                                                                                                                | Summed from shards and router                                                                             |
| `queryExec.totalAcquisitionDelinquencyMillis`                  | Total time waiting for slow acquisitions                                                                                                                                    | Summed from shards and router                                                                             |
| `queryExec.maxAcquisitionDelinquencyMillis`                    | Max time waiting for a slow acquisition                                                                                                                                     | Max across shards and router                                                                              |
| `queryExec.totalTimeQueuedMicros`                              | Time spent queued for execution control                                                                                                                                     | Summed from shards and router                                                                             |
| `queryExec.totalAdmissions`                                    | Number of admission control events                                                                                                                                          | Summed from shards and router                                                                             |
| `queryExec.wasLoadShed`                                        | Whether query was load shed                                                                                                                                                 | ORed across shards                                                                                        |
| `queryExec.wasDeprioritized`                                   | Whether query was deprioritized                                                                                                                                             | ORed across shards                                                                                        |
| `queryExec.wasMarkedNonDeprioritizable`                        | Whether query was marked as non-deprioritizable, preventing deprioritization by admission control                                                                           | ORed across shards                                                                                        |
| `queryExec.numInterruptChecksPerSec`                           | Interrupt check frequency                                                                                                                                                   | Summed from shards and router                                                                             |
| `queryExec.overdueInterruptApproxMaxMillis`                    | Max overdue interrupt time                                                                                                                                                  | Max across shards and router                                                                              |
| `queryExec.peakTrackedMemBytes`                                | Peak memory usage for node                                                                                                                                                  | Max of node max                                                                                           |
| `queryExec.clusterPeakTrackedMemBytes`                         | Peak memory usage across cluster                                                                                                                                            | Sum of shard maxes and router max                                                                         |
| **Query Planner Metrics** (`queryPlanner`)                     |                                                                                                                                                                             |                                                                                                           |
| `queryPlanner.hasSortStage`                                    | Whether query used a sort stage                                                                                                                                             | ORed across shards                                                                                        |
| `queryPlanner.usedDisk`                                        | Whether query spilled to disk                                                                                                                                               | ORed across shards                                                                                        |
| `queryPlanner.fromMultiPlanner`                                | Whether multi-planner was used                                                                                                                                              | ORed across shards                                                                                        |
| `queryPlanner.fromPlanCache`                                   | Whether plan came from cache                                                                                                                                                | ANDed across shards (any miss = false)                                                                    |
| `queryPlanner.planShapeCounters`                               | Counts about the winning plans observed across executions, in three categories: plan shape patterns, counts of specific QuerySolutionNodes, and access path characteristics | Summed from shards via `DataBearingNodeMetrics` (per-counter counts added together)                       |
| `queryPlanner.planningTimeMicros`                              | Time spent in query planning                                                                                                                                                | Summed from shards and router                                                                             |
| `queryPlanner.planSelectionStrategy.<strategy>`                | Per-strategy count of the executions whose winning plan that strategy selected, and the planning and execution time of those executions                                     | Recorded on the planning node; if shards diverge, the last reported value is kept                         |
| **Cost-Based Ranker Metrics** (`queryPlanner.costBasedRanker`) |                                                                                                                                                                             |                                                                                                           |
| `queryPlanner.costBasedRanker.cardinalityEstimationMethods`    | CE methods used (histogram/sampling/heuristics/mixed/metadata/code/hyperloglog counts)                                                                                      | Summed from shards                                                                                        |
| `queryPlanner.costBasedRanker.nDocsSampled`                    | Documents sampled for CE                                                                                                                                                    | Summed from shards                                                                                        |
| `queryPlanner.costBasedRanker.qErrorHistograms`                | Q-error of CBR cardinality estimates vs. observed cardinalities, per measured quantity                                                                                      | Recorded by the executing node only; never aggregated on a router                                         |
| **Write Metrics** (`writes`)                                   |                                                                                                                                                                             |                                                                                                           |
| `writes.nMatched`                                              | Documents matched by update                                                                                                                                                 | Zero for reads; for writes, summed from shards                                                            |
| `writes.nUpserted`                                             | Documents inserted by upsert                                                                                                                                                | Zero for reads; for writes, summed from shards                                                            |
| `writes.nModified`                                             | Existing documents modified                                                                                                                                                 | Zero for reads; for writes, summed from shards                                                            |
| `writes.nDeleted`                                              | Documents deleted                                                                                                                                                           | Zero for reads; for writes, summed from shards                                                            |
| `writes.nInserted`                                             | Documents inserted (non-upsert)                                                                                                                                             | Zero for reads; for writes, summed from shards                                                            |
| `writes.nUpdateOps`                                            | Number of update operations in request                                                                                                                                      | Zero for reads; for writes, number of update ops in client batch                                          |
| `writes.nDeleteOps`                                            | Number of delete operations in request                                                                                                                                      | Zero for reads; for writes, number of delete ops in client batch                                          |
| `writes.nInsertOps`                                            | Number of insert operations in the bulkWrite insert group                                                                                                                   | Zero for reads; for bulkWrite inserts, number of insert ops in the executed group                         |
| `writes.keysInserted`                                          | Index keys inserted during write index maintenance                                                                                                                          | Zero for reads; for writes, summed from shards                                                            |
| `writes.keysDeleted`                                           | Index keys deleted during write index maintenance                                                                                                                           | Zero for reads; for writes, summed from shards                                                            |
| **Supplemental Metrics** (`supplementalMetrics`)               |                                                                                                                                                                             |                                                                                                           |
| Engine type (Bonsai/SBE/Classic)                               | Which query engine was used                                                                                                                                                 | Always taken from local OpDebug                                                                           |
| `supplementalMetrics.VectorSearch`                             | `$vectorSearch`-specific metrics                                                                                                                                            | Always taken from local OpDebug                                                                           |
| `supplementalMetrics.JoinOptimization`                         | Join optimization metrics, see [Join Optimization Metrics](#join-optimization-metrics)                                                                                      | Always taken from local OpDebug (join optimization is unsupported on sharded collections)                 |

### Supplemental Metrics

Metrics that only apply to some queries live under `supplementalMetrics`, keyed by
[`SupplementalMetricType`][supplemental metrics stats]. Each key is present only for shapes that
actually produced that kind of metric, so the section stays empty for queries that don't use the
corresponding feature. See [supplemental_metrics_stats.h][supplemental metrics stats] for how to add
a new type.

#### Join Optimization Metrics

Collected under `supplementalMetrics.JoinOptimization` for aggregations that reach the join
optimizer (see [join_ordering][join optimizer]). Because join optimization does not run on sharded
collections, these are always collected locally and never rolled up from shards.

Numeric metrics are `AggregatedMetric`s, reported as a subobject of `{sum, max, min, sumOfSquares}`
over all recorded executions of the shape. Boolean metrics are `AggregatedBool`s, reported as
`{true, false}` counts.

| Metric                             | Type             | Description                                                                                            |
| ---------------------------------- | ---------------- | ------------------------------------------------------------------------------------------------------ |
| `updateCount`                      | count            | Number of executions of this shape aggregated into this entry. Denominator for the metrics below.      |
| `joinOptimizable`                  | bool             | Whether the query was eligible for join optimization.                                                  |
| `fallbackReasons`                  | sparse counts    | Why join optimization stopped, broken down by reason. See [Fallback Reasons](#fallback-reasons).       |
| `joinOptRetried`                   | bool             | Whether the query was retried without query settings after failing to plan with them.                  |
| `numNamespaces`                    | counter          | Total number of namespaces in the query.                                                               |
| `numLookupsInSuffix`               | counter          | Number of `$lookup` stages in the query that could not be pushed into the join graph.                  |
| `numJoinGraphNodes`                | counter          | Number of nodes in the join graph.                                                                     |
| `numSyntacticEdges`                | counter          | Number of edges in the join graph before inference.                                                    |
| `numInferredEdges`                 | counter          | Number of edges added by predicate inference.                                                          |
| `numSyntacticExprJoinPredicates`   | counter          | Number of `$expr` equality join predicates in the join graph, before inference.                        |
| `numSyntacticEqJoinPredicates`     | counter          | Number of simple equality (`$eq`) join predicates in the join graph, before inference.                 |
| `numInferredEqJoinPredicates`      | counter          | Number of simple equality (`$eq`) join predicates that were inferred.                                  |
| `numInferredSingleTablePredicates` | counter          | Number of single-table predicates propagated to other tables.                                          |
| `isStar`                           | bool             | Whether the join graph is a star.                                                                      |
| `isChain`                          | bool             | Whether the join graph is a chain (linear).                                                            |
| `isCycle`                          | bool             | Whether the join graph contains a cycle.                                                               |
| `isClique`                         | bool             | Whether the join graph forms a clique.                                                                 |
| `numSuffixSourcesPushedToSbe`      | counter          | Number of document sources after the join-optimizable prefix that were lowered into SBE.               |
| `numResidualClassicSources`        | counter          | Number of "residual" document sources that could not be lowered to SBE and ran in DocumentSource land. |
| `joinModelingTimeMicros`           | counter (micros) | Time to extract a join model from the query: graph construction, path resolution, predicate inference. |
| `sbeLoweringTimeMicros`            | counter (micros) | Time to lower the chosen QSN tree to SBE.                                                              |

The join graph shape flags are not mutually exclusive: a two-node graph is a clique, a star and a
chain at once, and a three-node path is both a chain and a star.

##### Plan Enumeration Metrics

The metrics below are only recorded when plan enumeration actually runs, which it does not on a join
plan cache hit. They are therefore reported alongside their own counter, `numPlanEnumerations`,
which should be used as the denominator rather than `updateCount`. The whole group is omitted when
this shape never enumerated a plan.

| Metric                               | Type             | Description                                                                                                                                                                                                                            |
| ------------------------------------ | ---------------- | -------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `numPlanEnumerations`                | count            | Number of executions of this shape that ran plan enumeration.                                                                                                                                                                          |
| `numPlansEnumerated`                 | counter          | Number of plans considered in the final subset.                                                                                                                                                                                        |
| `numHashJoins`                       | counter          | Number of hash joins enumerated.                                                                                                                                                                                                       |
| `numIndexedNestedLoopJoins`          | counter          | Number of indexed nested loop joins enumerated.                                                                                                                                                                                        |
| `numNestedLoopJoins`                 | counter          | Number of nested loop joins enumerated.                                                                                                                                                                                                |
| `numFinalPlanHashJoins`              | counter          | Number of hash joins in the winning plan.                                                                                                                                                                                              |
| `numFinalPlanIndexedNestedLoopJoins` | counter          | Number of indexed nested loop joins in the winning plan.                                                                                                                                                                               |
| `numFinalPlanNestedLoopJoins`        | counter          | Number of nested loop joins in the winning plan.                                                                                                                                                                                       |
| `numJoinNodesRejectedByCost`         | counter          | Number of join nodes considered but not memoized because their cost was too high.                                                                                                                                                      |
| `numMemoizedNodes`                   | counter          | Number of nodes memoized.                                                                                                                                                                                                              |
| `winningPlanCost`                    | counter (double) | Cost of the winning plan.                                                                                                                                                                                                              |
| `numSamplingCalls`                   | counter          | Number of times join optimization sampled for cardinality estimation.                                                                                                                                                                  |
| `numPersistentSamplesUsed`           | counter          | Number of persistent samples that could be reused instead of sampling.                                                                                                                                                                 |
| `numUniqueIndexesUsedForNDV`         | counter          | Number of unique indexes used for NDV estimation.                                                                                                                                                                                      |
| `samplingTimeMicros`                 | counter (micros) | Time spent acquiring samples for cardinality estimation.                                                                                                                                                                               |
| `cbrPlanningTimeMicros`              | counter (micros) | Time spent generating single-table access plans in CBR.                                                                                                                                                                                |
| `planEnumerationTimeMicros`          | counter (micros) | Time spent enumerating plans and picking a winner.                                                                                                                                                                                     |
| `ceTimeMicros`                       | counter (micros) | Time spent evaluating cardinality estimates for join optimization, separate from CE in CBR.                                                                                                                                            |
| `numPersistentNDVStatsUsed`          | counter          | Number of persisted NDV statistics (analyze statType "fieldStats") that served join planning.                                                                                                                                          |
| `numApproxLeafPagesUnavailable`      | counter          | Number of join-graph collections without a usable approximate leaf page count from the storage engine, forcing cost estimation onto the size-based page estimate. Omitted if planning failed before catalog statistics were collected. |

##### Fallback Reasons

`fallbackReasons` is a sparse counter map: only reasons actually hit by this shape appear, and the
whole subobject is omitted when no execution ever fell back. Reasons are reported under their
[`JoinFallbackReason`][fallback reason] enumerator name with the leading `k` stripped and the first
character lowercased, e.g. `kTooManyNodes` is reported as `tooManyNodes`.

At most one reason is recorded per execution, and it is interpreted alongside `joinOptimizable`:

- `joinOptimizable: false` — why join optimization bailed out entirely and the query ran as regular
  `$lookup`s.
- `joinOptimizable: true` — why the join graph prefix stopped growing. The query was optimized, but
  only over that prefix; `numJoinGraphNodes` and `numLookupsInSuffix` say how much.

Where both apply — a prefix that stopped early and then failed later anyway — the terminal reason
wins, since it is the one that decided the outcome. The full list of reasons and their meanings
lives in [fallback_reason.h][fallback reason].

### Metrics Categorization Guidelines

Place a metric at the **top level** if it provides general information about the stats entry (e.g.
`firstSeenTimestamp`) or is an overall timing metric (e.g. `cpuNanos`) - keeping timing metrics
top-level leaves room for sub-components in a nested section and avoids ambiguity about clock
boundaries.

Place a metric in a **nested subsection** when it belongs to a specific functionality or component.
When naming the subsection and metric, consider: where is it collected, and which part of the system
is it meant to help debug?

### Rate Limiting

Whether or not query stats will be recorded for a specific query execution depends on a Rate
Limiter, which limits the number of recordings based on the [server parameters](#server-parameters).
The goal of the rate limiter is to minimize impact to overall system performance through restricting
traffic. Our rate limiter provides two algorithms: Window-based policy and sample-based policy.
Window-based policy limits the number of recordings per second, whereas sample-based policy limits
the fraction of queries to be recorded. If a query is run but the rate limiter decides not to record
it, the query will still execute as expected but query stats will not be updated in the query stats
store. See details [here](rate_limiting.h).

### Write Commands

Query stats are also collected for the write commands (`update`, `delete`, and `insert`). Unlike the
read commands, which register through `registerRequest` during planning, write commands register
through [`registerWriteRequest`][register write request] from the write execution path (see
`write_ops_exec.cpp`).

A few considerations are specific to write commands:

- **No cursors / getMores.** Write commands do not return a cursor, so there is no accumulation
  across `getMore`s. Metrics are captured once when the command completes. Consequently
  `queryExec.docsReturned` is always zero for writes, and the write-specific counts are reported
  under the [`writes`](#metrics-reference) section of the metrics (e.g. `nDeleted`, `nDeleteOps` for
  deletes; `nModified`, `nMatched`, `nUpserted`, `nUpdateOps` for updates).
- **Batches.** A single client write command may carry a batch of multiple statements. How those
  statements map to query stats differs between `update`/`delete` and `insert`:

  - **Update and delete** register and record _per statement_, not per command. Each op-entry in the
    batch has its own `q` filter, which drives an independent query shape and query plan, so every
    statement makes its own `registerWriteRequest` call and passes through the
    [rate limiter](#rate-limiting) on its own — some statements in a batch may be sampled for query
    stats while others in the same command are not. Each sampled statement then collects its metrics
    separately and is recorded as its own execution observation. The `nDeleteOps`/`nUpdateOps` field
    still records the size of the full client batch on each statement's observation.

  - **Insert** registers and records _per command_. All documents in an insert batch share the same
    command shape — there is no per-document filter — so `registerWriteRequest` is called once
    before the batch loop and metrics are collected once after it. As a result either the entire
    command is sampled or none of it is, and the `nInserted` metric reflects the total number of
    documents written by the command.

#### bulkWrite

A `bulkWrite` records each op under its own bulkWrite query shape (`command: "bulkWrite"` plus
`op`), keyed separately from the standalone write commands.

- **Update and delete ops** register and record _per op_, like the standalone commands.
- **Insert ops** execute as batches: a run of adjacent inserts on the same namespace makes one
  sampling decision and is recorded as one execution, like a batched insert command. Its
  `nInsertOps` metric counts the insert ops the client wrote in the run, regardless of whether each
  op succeeds, while `nInserted` counts the documents the run actually inserted. A run whose inserts
  all fail is still recorded as one execution with an `nInserted` of zero. A metric's sum divided by
  `nInsertOps.sum` gives the average per insert op.

### Explain

Non-aggregate command types take separate paths when the command is run as an explain as opposed to
when they are not run as an explain. We do not collect query stats metrics on the explain-only
paths. However, aggregate explains run through the same path as non-explains, so query stats are
collected for aggregate explains.

In the aggregate case, `explain` is not included in the query shape, so an aggregation command that
has `explain: true`, vs. the same command without it will have the same query shape. However we do
want to collect separate metrics for these as they are different, so we include `explain` as a
dimension in the query stats store key if present (for agg only).

### Views

Queries on views are always run as an aggregation, since the view is defined as a pipeline. Because
of this, query stats for non-aggregate commands on views would be registered and collected as
aggregates without intervention. There are two considerations here:

#### 1. Registering the request

We want all commands on views to be registered as the original command type rather than as an
aggregate. We do this by making sure to call `registerRequest` before the top-level command path
redirects to the aggregate path, which sets the query stats store key on `CurOp`. This will prevent
it from being regenerated as an agg.

However, note that there are special cases even beyond this. When a query is rate-limited in the
original `registerRequest` call, or when it is being run as an explain, we will not set the query
stats store key, but we still do not want the aggregate path to register the request. To handle this
case, we set the `disableForSubqueryExecution` flag on the `OpDebug.QueryStatsInfo` struct to
indicate that this request should not be registered for query stats.

#### 2. Collecting the metrics

Regardless of where the query stats store key was generated, the aggregate path will attempt to
collect metrics for any query that has a key populated on `OpDebug`. This is acceptable in many
cases, but for commands that must do post-processing after running the view aggregation pipeline
(specifically, the distinct command), this results in incorrect metrics. These commands must take
care to not pass the generated query stats store key to the aggregation path and instead collect
metrics on their own after the aggregation pipeline is complete.

### Change Streams

Query stats also behaves a bit differently for change stream queries. For change stream collections,
like normal collections, we will still collect query stats on creation. However, an important
difference is that we will actually treat each `getMore` as its own query, and collect and update
query stats for each one rather than accumulating them on the cursor and recording once execution
completes. We have a flag to determine whether the collection has a change stream and decide based
on that whether to take the change stream approach.

## Metric Retrieval

To retrieve the stats gathered in the `QueryStatsStore`, there is a new aggregation stage,
`$queryStats`. This stage must be the first in a pipeline and it must be run against the admin
database. The structure of the command is as follows (note `aggregate: 1` reflecting there is no
collection):

```js
db.adminCommand({
  aggregate: 1,
  pipeline: [
    {
      $queryStats: {
        tranformIdentifiers: {
          algorithm: "hmac-sha-256",
          hmacKey: BinData(8, "87c4082f169d3fef0eef34dc8e23458cbb457c3sf3n2") /* bindata
                subtype 8 - a new type for sensitive data */,
        },
      },
    },
  ],
});
```

`transformIdentifiers` is optional. If not present, we will generate the regular Query Stats Key. If
present:

- `algorithm` is required and the only currently supported option is "hmac-sha-256".
- `hmacKey` is required
- We will generate the [One-way Tokenized](#glossary) Query Stats Key by applying the "hmac-sha-256"
  to the names of any field, collection, or database. Application Name field is not transformed.

The query stats store will output one document for each query stats key, which is structured in the
following way:

```js
{
    key: {/* Query Stats Key */},
    keyHash: string,
    queryShapeHash: string,
    asOf: ISODate(/* … */),
    metrics: {
        lastExecutionMicros:  0,
        execCount:            0,
        totalExecMicros:      {sum: 0, max: 0, min: 0, sumOfSquares: 0},
        cpuNanos:             {sum: 0, max: 0, min: 0, sumOfSquares: 0},
        workingTimeMillis:    {sum: 0, max: 0, min: 0, sumOfSquares: 0},
        cursor: {
            firstResponseExecMicros: {sum: 0, max: 0, min: 0, sumOfSquares: 0},
        },
        queryExec: {
            docsReturned:                      {sum: 0, max: 0, min: 0, sumOfSquares: 0},
            keysExamined:                      {sum: 0, max: 0, min: 0, sumOfSquares: 0},
            docsExamined:                      {sum: 0, max: 0, min: 0, sumOfSquares: 0},
            bytesRead:                         {sum: 0, max: 0, min: 0, sumOfSquares: 0},
            readTimeMicros:                    {sum: 0, max: 0, min: 0, sumOfSquares: 0},
            delinquentAcquisitions:            {sum: 0, max: 0, min: 0, sumOfSquares: 0},
            totalAcquisitionDelinquencyMillis: {sum: 0, max: 0, min: 0, sumOfSquares: 0},
            maxAcquisitionDelinquencyMillis:   {sum: 0, max: 0, min: 0, sumOfSquares: 0},
            totalTimeQueuedMicros:             {sum: 0, max: 0, min: 0, sumOfSquares: 0},
            totalAdmissions:                   {sum: 0, max: 0, min: 0, sumOfSquares: 0},
            wasLoadShed:                       {trueCount: 0, falseCount: 0},
            wasDeprioritized:                  {trueCount: 0, falseCount: 0},
            numInterruptChecksPerSec:          {sum: 0, max: 0, min: 0, sumOfSquares: 0},
            overdueInterruptApproxMaxMillis:   {sum: 0, max: 0, min: 0, sumOfSquares: 0},
            peakTrackedMemBytes:               {sum: 0, max: 0, min: 0, sumOfSquares: 0},
            clusterPeakTrackedMemBytes:        {sum: 0, max: 0, min: 0, sumOfSquares: 0},
        },
        queryPlanner: {
            hasSortStage:       {trueCount: 0, falseCount: 0},
            usedDisk:           {trueCount: 0, falseCount: 0},
            fromMultiPlanner:   {trueCount: 0, falseCount: 0},
            fromPlanCache:      {trueCount: 0, falseCount: 0},
            planningTimeMicros: {sum: 0, max: 0, min: 0, sumOfSquares: 0},
            planSelectionStrategy: {
                multiPlanning: {
                    count:              0,
                    planningTimeMicros: {sum: 0, max: 0, min: 0, sumOfSquares: 0},
                    totalExecMicros:    {sum: 0, max: 0, min: 0, sumOfSquares: 0},
                },
                costBased: {/* … */}
            },
            costBasedRanker: {
                cardinalityEstimationMethods: {/* … */},
                nDocsSampled:                {sum: 0, max: 0, min: 0, sumOfSquares: 0},
                qErrorHistograms: {
                    collscanDocs: {"1": 0, "1.5": 0, /* … */},
                    ixscanDocs:   {/* … */},
                    ixscanKeys:   {/* … */},
                    ixscanSeeks:  {/* … */},
                    fetchDocs:    {/* … */},
                },
            },
        },
        writes: {
            nMatched:   {sum: 0, max: 0, min: 0, sumOfSquares: 0},
            nUpserted:  {sum: 0, max: 0, min: 0, sumOfSquares: 0},
            nModified:  {sum: 0, max: 0, min: 0, sumOfSquares: 0},
            nDeleted:   {sum: 0, max: 0, min: 0, sumOfSquares: 0},
            nInserted:  {sum: 0, max: 0, min: 0, sumOfSquares: 0},
            nUpdateOps: {sum: 0, max: 0, min: 0, sumOfSquares: 0},
            nDeleteOps: {sum: 0, max: 0, min: 0, sumOfSquares: 0},
            nInsertOps: {sum: 0, max: 0, min: 0, sumOfSquares: 0},
            keysInserted: {sum: 0, max: 0, min: 0, sumOfSquares: 0},
            keysDeleted:  {sum: 0, max: 0, min: 0, sumOfSquares: 0},
        },
        firstSeenTimestamp:  ISODate(/* … */),
        latestSeenTimestamp: ISODate(/* … */),
    }
}
```

- `key`: Query Stats Key.
- `keyHash`: Hash of the Query Stats Store Key representative value. Corresponds to the `key` field.
- `queryShapeHash`: Hash of the Query Shape representative value. Corresponds to the
  `key.queryShape` field. This is particularly useful for cross-referencing query statistics with
  Persistent Query Settings.
- `asOf`: UTC time when $queryStats read this entry from the store. This will not return the same
  UTC time for each result. The data structure used for the store is partitioned, and each partition
  will be read at a snapshot individually. You may see up to the number of partitions in unique
  timestamps returned by one $queryStats cursor. One exception: when the top-K sort optimization
  applies, entries are copied out of the store during a single scan and all results report the
  timestamp captured at the start of that scan.
- `metrics`: the metrics collected; these may be flawed due to:
  - Server restarts, which will reset metrics.
  - LRU eviction, which will reset metrics.
  - Rate limiting, which will skew metrics.
- `metrics.execCount`: Number of recorded observations of this query.
- `metrics.firstSeenTimestamp`: UTC time taken at query completion (including getMores) for the
  first recording of this query stats store entry.
- `metrics.latestSeenTimestamp`: UTC time taken at query completion (including getMores) for the
  latest recording of this query stats store entry.
- `metrics.lastExecutionMicros`: Estimated time spent processing the latest query (akin to
  "totalExecMicros", not "cursor.firstResponseExecMicros").
- `metrics.totalExecMicros`: Estimated time spent computing and returning all batches, which is the
  same as the above for single-batch queries, as well as for change streams.
- `metrics.cpuNanos`: Estimated total CPU time spent by a query operation in nanoseconds. This value
  should always be greater than 0 and will not be returned on platforms other than Linux, since
  collecting cpu time is only supported on Linux.
- `metrics.workingTimeMillis`: Various broken down statistics for the estimated time spent executing
  this query, excluding time spent blocked.
- `metrics.cursor.firstResponseExecMicros`: Estimated time spent computing and returning the first
  batch.
- `metrics.queryExec.docsReturned`: Various broken down statistics for the number of documents
  returned by observation of this query.
- `metrics.queryExec.keysExamined`: Various broken down statistics for the number of index keys
  examined while executing this query, including getMores.
- `metrics.queryExec.docsExamined`: Various broken down statistics for the number of documents
  examined while executing this query, including getMores.
- `metrics.queryExec.bytesRead`: Various broken down statistics for the number of bytes read from
  disk while executing this query, including getMores.
- `metrics.queryExec.readTimeMicros`: Various broken down statistics for the amount of time spent
  reading from disk while executing this query, including getMores.
- `metrics.queryExec.delinquentAcquisitions`: Number of times that an execution ticket acquisition
  was overdue by a query operation, including getMores.
- `metrics.queryExec.totalAcquisitionDelinquencyMillis`: Total time in milliseconds that an
  execution ticket acquisition was overdue by a query operation, including getMores.
- `metrics.queryExec.maxAcquisitionDelinquencyMillis`: Maximum time in milliseconds that an
  execution ticket acquisition was overdue by a query operation, including getMores.
- `metrics.queryExec.totalTimeQueuedMicros`: Time spent queued for execution control.
- `metrics.queryExec.totalAdmissions`: Number of admission control events.
- `metrics.queryExec.wasLoadShed`: Aggregate counts of the number of query executions that were and
  were not load shed.
- `metrics.queryExec.wasDeprioritized`: Aggregate counts of the number of query executions that were
  and were not deprioritized.
- `metrics.queryExec.wasMarkedNonDeprioritizable`: Aggregate counts of the number of query
  executions that were and were not marked as non-deprioritizable.
- `metrics.queryExec.numInterruptChecksPerSec`: Number of times checkForInterrupt is called per
  second by a query operation, including getMores.
- `metrics.queryExec.overdueInterruptApproxMaxMillis`: Maximum time in milliseconds that
  checkForInterrupt was delayed for a sampled query operation, including getMores.
- `metrics.queryExec.peakTrackedMemBytes`: Peak memory usage for the node.
- `metrics.queryExec.clusterPeakTrackedMemBytes`: Peak memory usage across the cluster.
- `metrics.queryPlanner.hasSortStage`: Aggregate counts of the number of query executions that did
  and did not include a sort stage, respectively.
- `metrics.queryPlanner.usedDisk`: Aggregate counts of the number of query executions that did and
  did not use disk, respectively.
- `metrics.queryPlanner.fromMultiPlanner`: Aggregate counts of the number of query executions that
  did and did not use the multi-planner, respectively. A query is considered to have used the
  multi-planner if any internal query generated as part of its execution used the multi-planner.
- `metrics.queryPlanner.fromPlanCache`: Aggregate counts of the number of query executions that did
  and did not use the plan cache, respectively. A query is considered to have not used the plan
  cache if any internal query generated as part of its execution did not use the plan cache.
- `metrics.queryPlanner.planningTimeMicros`: The wall-clock time in microseconds from the moment a
  planning request is received to the moment the winning plan is finalized. This metric is expected
  to be positive regardless of whether the plan came from (e.g. multi-planner, cost-based ranker,
  plan cache).
- `metrics.queryPlanner.planSelectionStrategy`: Breaks the planning and execution time down by the
  strategy that selected the winning plan, keyed by the same strategy name that
  `currentOp().planRanker` reports (`multiPlanning`, `costBased`, `singlePlan`, `cachedPlan`,
  `express`, `joinOptimization`, `joinCachedPlan`). A strategy is present only if it selected the
  winning plan of at least one execution of this shape. Each entry reports `count`,
  `planningTimeMicros` and `totalExecMicros`, the latter two as aggregated statistics rather than
  histograms: a histogram per execution would cost too much on the query path. `count` uses the same
  unit as `execCount`: one per recorded execution. For a change stream, which records stats on every
  getMore rather than once per query, it counts batches even though the plan was selected only once.
  Only a single strategy is kept per recorded execution: the shards of a sharded collection plan
  independently, so if they diverge the time is attributed to the last strategy reported, and the
  breakdown is exact per node but approximate for a shape spread across several shards.
- `metrics.queryPlanner.costBasedRanker.cardinalityEstimationMethods`: Aggregate counts of the
  number of times a source of query plan cost estimate was used (e.g. sampling, heuristics). The
  count will be 0 if the source was not used.
- `metrics.queryPlanner.costBasedRanker.nDocsSampled`: The number of documents sampled when using
  cost-based ranker (CBR) with sampling method. This metric is expected to be 0 if CBR was not used
  to generate the plan or another CE method was used, like histogram.
- `metrics.queryPlanner.costBasedRanker.qErrorHistograms`: Histograms of the q-error -
  `max(actual/estimated, estimated/actual)` - between CBR's cardinality estimates and the
  cardinalities execution produced. One histogram per measured quantity: `collscanDocs`,
  `ixscanDocs`, `ixscanKeys` (keys scanned), `ixscanSeeks` and `fetchDocs`. Buckets are named by
  their lower bound; empty buckets and empty histograms are omitted. See
  [Q-error histograms](#q-error-histograms) for what is and is not measured.
- `metrics.writes`: Contains the metrics relevant to writes.
- `metrics.writes.nMatched`: The number of documents selected for update.
- `metrics.writes.nUpserted`: The number of documents inserted by an upsert.
- `metrics.writes.nModified`: The number of existing documents updated.
- `metrics.writes.nDeleted`: The number of documents deleted.
- `metrics.writes.nInserted`: The number of documents inserted (excluding upserts).
- `metrics.writes.nUpdateOps`: The number of updates in the original update request.
- `metrics.writes.nDeleteOps`: The number of deletes in the original delete request.
- `metrics.writes.nInsertOps`: The number of insert operations in the bulkWrite insert group.
- `metrics.writes.keysInserted`: The number of index keys inserted as part of index maintenance for
  the write. On a sharded cluster, the shards report this in their write responses and mongos sums
  it into the router-side entry, like the other `writes` document counts.
- `metrics.writes.keysDeleted`: The number of index keys deleted as part of index maintenance for
  the write. On a sharded cluster, the shards report this in their write responses and mongos sums
  it into the router-side entry, like the other `writes` document counts.

#### Permissions

`$queryStats` is restricted by two privilege actions:

- `queryStatsRead` privilege allows running `$queryStats` without passing the `transformIdentifiers`
  options.
- `queryStatsReadTransformed` allows running `$queryStats` with `transformIdentifiers` set. These
  two privileges are included in the clusterMonitor role in Atlas.

### Server Parameters

- `internalQueryStatsCacheSize`:

  - Max query stats store size, specified as a string like "4MB" or "1%". Defaults to 1% of the
    machine's total memory.
  - Query stats store is a LRU cache structure with partitions, so we may be under the cap due to
    implementation.

- `internalQueryStatsRateLimit`:

  - This parameter is deprecated. The sampling-based `queryStatsSampleRate` knob is the preferred
    way to rate-limit query stats collection.
  - The rate limit is an integer which imposes a maximum number of recordings per second. Default
    is 0. While `queryStatsSampleRate` is positive, sampling-based rate limiting takes precedence
    and this parameter has no effect; once `queryStatsSampleRate` is set to `0`, a rate limit of 0
    disables query stats collection for reads. Setting the parameter to -1 means there will be no
    rate limit.

- `queryStatsSampleRate`:

  - Previously named `internalQueryStatsSampleRate`. The old name is still accepted as a deprecated
    alias.
  - The sample rate is a floating-point number between 0.0 and 1.0, representing the fraction of
    queries for which stats will be recorded.
    - `0.0` - No query stats are recorded via sampling (0%).
    - `1.0` - All queries are recorded (100%).
  - When both `queryStatsSampleRate` and `internalQueryStatsRateLimit` are set to non-zero values,
    the sampling-based policy (`queryStatsSampleRate`) takes precedence over the window-based rate
    limiter.
  - The default value is `0.01` (1% of queries). When set to `0`, sampling-based rate limiting is
    disabled and query stats rate limiting falls back to the window-based policy controlled by
    `internalQueryStatsRateLimit`.
  - To disable query stats collection for reads, set both `queryStatsSampleRate` and
    `internalQueryStatsRateLimit` to `0`.

- `queryStatsWriteCmdSampleRate`:

  - Previously named `internalQueryStatsWriteCmdSampleRate`. The old name is still accepted as a
    deprecated alias.
  - This parameter is a floating-point number between 0.0 and 1.0, representing the fraction of
    write commands for which stats will be recorded. Default is `0.01` (1% of write commands).
    - `0.0` - No query stats are recorded for write commands (0%).
    - `1.0` - All write commands are recorded (100%).
  - This parameter is independent of `queryStatsSampleRate` and `internalQueryStatsRateLimit`, which
    govern only query stats collection for reads. Setting it to `0` disables recording query stats
    for write commands.

- `logComponentVerbosity.queryStats`:
  - Controls the logging behavior for query stats. See [Logging](#logging) for details.

### Logging

Setting `logComponentVerbosity.queryStats` will do the following for each level:

- Level 0 (default): Nothing will be logged.
- Level 1 or higher: Invocations of $queryStats will be logged if and only if the algorithm is
  "hmac-sha-256". The specification of the $queryStats stage is logged, with any provided hmac key
  redacted.
- Level 2 or higher: Nothing extra, reserved for future use.
- Level 3 or higher: All results of any "hmac-sha-256" $queryStats invocation are logged. Each
  result will be its own entry and there will be one final entry that says "we finished".
- Levels 4 and 5 do nothing extra.

### Server Status Metrics

The following will be added to the `serverStatus.metrics`:

```js
queryStats: {
    numEvicted: NumberLong(0),
    numHmacApplicationErrors: NumberLong(0),
    numQueryStatsStoreWriteErrors: NumberLong(0),
    numRateLimitedRequests: NumberLong(0),
    queryStatsStoreSizeEstimateBytes: NumberLong(0)
    numTopKOptimizations: NumberLong(0)
}
```

# Glossary

**Query Execution**: This term implies the overall execution of what a client would consider one
query, but which may or may not involve one or more getMore commands to iterate a cursor. For
example, a find command and two getMore commands on the returned cursor is one query execution. An
aggregate command which returns everything in one batch is also one query execution.

**One-way Tokenized Object**: A one-way tokenized object has an HMAC hashing function applied to
particular sensitive elements/pieces of an object. It is "one-way" because it is never meant to be
undone. This allows us to detect when two queries are using the same identifiers, but never to
reveal what those identifiers were.

**KeyHash**: The base64 SHA256 of the representative query stats key, emitted as the `keyHash` field
of `$queryStats` output. We call this the _user-visible hash_. It is distinct from the store key
(`absl::HashOf(Key)`) the store is keyed and partitioned by, and from the _Query Stats Store Key_
(the `Key` object) it is derived from. The [KeyHash Index](#the-keyhash-index) maps `keyHash` to the
store key.

**Query Shape**: [Query Shape](../query_shape/README.md)

**Query Stats Key**: Also known as the _Query Stats Store Key_, this is the collection of attributes
championed by the query shape which identifies one grouping of metrics. The $queryStats stage will
output one document per query stats key - output in the "key" field.

<!-- Links -->

[disambiguation]: /src/mongo/db/query/README_query_shape_disambiguation.md
[fallback reason]: /src/mongo/db/query/compiler/optimizer/join/fallback_reason.h
[join optimizer]: /src/mongo/db/query/compiler/optimizer/join/
[query shape]: /src/mongo/db/query/query_shape/README.md
[supplemental metrics stats]: /src/mongo/db/query/query_stats/supplemental_metrics_stats.h
[query stats store]:
  https://github.com/mongodb/mongo/blob/3cc7cd2a439e25fff9dd26fb1f94057d837a06f9/src/mongo/db/query/query_stats/query_stats.h#L100-L104
[partition calculation comment]:
  https://github.com/mongodb/mongo/blob/3cc7cd2a439e25fff9dd26fb1f94057d837a06f9/src/mongo/db/query/query_stats/query_stats.cpp#L173-179
[register request]:
  https://github.com/mongodb/mongo/blob/3cc7cd2a439e25fff9dd26fb1f94057d837a06f9/src/mongo/db/query/query_stats/query_stats.h#L196-L199
[register write request]:
  https://github.com/mongodb/mongo/blob/d00dff4bd4e356d0d45fe672583fca3c8a01d823/src/mongo/db/query/query_stats/query_stats.h#L191-L208
[write query stats]:
  https://github.com/mongodb/mongo/blob/3cc7cd2a439e25fff9dd26fb1f94057d837a06f9/src/mongo/db/query/query_stats/query_stats.h#L253-L258
[write query stats comments]:
  https://github.com/mongodb/mongo/blob/3cc7cd2a439e25fff9dd26fb1f94057d837a06f9/src/mongo/db/query/query_stats/query_stats.h#L243-L252
[query stats will never exhaust]:
  https://github.com/mongodb/mongo/blob/8be794e1983e2b24938489ad2b018b630ea9b563/src/mongo/db/clientcursor.h#L510

## Q-error histograms

`queryPlanner.costBasedRanker.qErrorHistograms` reports how far the cost-based ranker's cardinality
estimates were from the cardinalities execution actually produced, bucketed by the ratio between
them. It is gated by `featureFlagQueryStatsQErrorHistogram` and, like the rest of the
`costBasedRanker` subsection, by `featureFlagQueryStatsCBRMetrics`.

### How a value gets there

Each PlanExecutor whose plan CBR estimated owns a `QErrorRecorder`, built once at plan finalization.
The recorder resolves every estimate it needs into a plain value at that point and retains no
`QuerySolutionNode` pointers, so it cannot be affected by an estimate map outliving the candidate
plans that produced its keys.

Observations are harvested from `PlanExplainer::getSummaryStats()`, which every command path already
calls where a plan's statistics are meaningful. Harvesting is idempotent per scan stage: a stage is
recorded the first time that stage reports end-of-stream, and never again. There is no plan-level
"exhausted" condition for a caller to compute, and therefore no path on which it can be computed
wrongly.

Each recorder commits into one `QErrorHistogramSink` per query, which lives on the query's
`QueryLifespan` and is therefore shared by the outer plan, every sub-pipeline (`$lookup`,
`$unionWith`, `$facet`, `$graphLookup`), and every getMore batch. The sink is append-only - reads
are non-destructive snapshots - so a nested command, a retry, a sibling cursor or a teardown path
cannot discard or double-count another scope's data.

Publication happens once, where query stats are written: after the command completes for an
immediate command, and at cursor disposal for a cursor-backed one. The cursor reads the snapshot
through the `QueryLifespan` handle it retains, not through whatever operation is disposing it, so
`killCursors`, the cursor reaper and shutdown all publish the same data.

"Once" is what makes an append-only sink and a non-destructive read sound together, and the sink
checks it rather than assuming it. An `OperationContext` is not by itself one publication: a batched
write registers a key per statement, and a nested command run through `DBDirectClient` pushes its
own `CurOp` and can register its own key, while both share the parent's lifespan. `registerRequest`
therefore counts every key registered against the query, and the sink publishes only when there is
exactly one - otherwise nobody publishes, rather than two shapes each claiming the other's scans. A
retry that re-plans and re-executes contributes the work it actually redid; nothing is rolled back,
because nothing can be.

### What is measured

| Field          | CBR estimate  | Observed value                         |
| -------------- | ------------- | -------------------------------------- |
| `collscanDocs` | `outCE`       | documents the collection scan produced |
| `ixscanDocs`   | `outCE`       | documents the index scan produced      |
| `ixscanKeys`   | `inCE`        | index keys examined                    |
| `ixscanSeeks`  | `indexSeekCE` | index seeks performed                  |
| `fetchDocs`    | `outCE`       | documents the fetch produced           |

### What is deliberately not measured

- Plans the multi-planner selected, and plans recovered from the plan cache: CBR did not rank them
  on this execution, so there is no estimate of the executing plan to compare against.
- Explain: explain reports the estimates directly, so a histogram would add nothing.
- Updates and deletes. A batched write runs several statements on one `OperationContext`, each with
  its own query-stats key and its own publication, while the sink is scoped to that one
  `OperationContext`. Publishing a per-query total once per statement would attribute earlier
  statements' observations to later statements' shapes, so write plans record nothing rather than
  the sink being made destructive to compensate.
- Tailable cursors and change streams: their scans are reopened and never reach a final cardinality.
- Multikey index scans: for a multikey index the keys a scan produces and the documents the plan
  sees diverge, so `outCE` and the stage's advance count do not measure the same thing.
- SBE stages opened more than once, such as the inner side of a nested-loop join: SBE keeps counters
  cumulative across openings, so comparing a total against a single opening's estimate would produce
  a wrong observation rather than a missing one.
- Scans that did not finish, for example because an outer `$limit` stopped the plan or the cursor
  was killed: they have no final cardinality. Scans of the _same_ query that did finish are still
  reported.
- Routers. The histograms are recorded by the node that executes the plan and are never attached to
  a cursor reply or merged into a router's own query-stats entry. On a sharded cluster, query stats
  on each shard carry that shard's histograms.
- Operations that open more than one cursor, such as an exchange or a sharded `$search`. Only the
  first cursor holds the query-stats key, so it is the only one that publishes, and it can be
  disposed while a sibling is still pulling from the shared plan. Rather than publish a total that
  silently omits whatever finished after that point - which is a biased sample, not a smaller one -
  such a query publishes nothing.

### What is stored

For each field above, query stats carries a histogram of the q-errors observed for it: one count per
bucket, where a q-error is `max(actual/estimated, estimated/actual)` and the buckets are `lt1`, `1`,
`1.1`, `1.25`, `1.5`, `2`, `3`, `5`, `10`, `100` and `1000`. The counts accumulate over every
completed scan of the query - across the outer plan, sub-pipelines and getMore batches - and empty
buckets are omitted from the serialized output.
