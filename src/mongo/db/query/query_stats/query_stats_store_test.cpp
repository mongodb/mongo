// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/base/error_codes.h"
#include "mongo/base/status_with.h"
#include "mongo/bson/bson_validate.h"
#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/json.h"
#include "mongo/db/basic_types_gen.h"
#include "mongo/db/commands/server_status/server_status_metric.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/pipeline/aggregate_command_gen.h"
#include "mongo/db/pipeline/expression_context.h"
#include "mongo/db/pipeline/expression_context_builder.h"
#include "mongo/db/pipeline/expression_context_for_test.h"
#include "mongo/db/pipeline/pipeline.h"
#include "mongo/db/pipeline/pipeline_factory.h"
#include "mongo/db/query/find_command.h"
#include "mongo/db/query/parsed_find_command.h"
#include "mongo/db/query/query_shape/serialization_options.h"
#include "mongo/db/query/query_shape/shape_helpers.h"
#include "mongo/db/query/query_stats/agg_key.h"
#include "mongo/db/query/query_stats/aggregated_metric.h"
#include "mongo/db/query/query_stats/find_key.h"
#include "mongo/db/query/query_stats/key.h"
#include "mongo/db/query/query_stats/optimizer_metrics_stats_entry.h"
#include "mongo/db/query/query_stats/plan_shape_counters/plan_shape_counts.h"
#include "mongo/db/query/query_stats/query_stats.h"
#include "mongo/db/query/query_stats/supplemental_metrics_stats.h"
#include "mongo/db/service_context_test_fixture.h"
#include "mongo/db/shard_role/shard_catalog/collection_type.h"
#include "mongo/db/topology/cluster_role.h"
#include "mongo/platform/decimal128.h"
#include "mongo/transport/mock_session.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/intrusive_counter.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include <absl/hash/hash.h>
#include <boost/cstdint.hpp>
#include <boost/none.hpp>
#include <boost/smart_ptr/intrusive_ptr.hpp>

using namespace std::literals::string_view_literals;

namespace mongo::query_stats {

int countAllEntries(const QueryStatsStore& store) {
    int numKeys = 0;
    store.forEach([&](auto&& key, auto&& entry) { numKeys++; });
    return numKeys;
}

BSONObj buildLargeAndFilter(int numClauses) {
    BSONObjBuilder bob;
    BSONArrayBuilder andBob(bob.subarrayStart("$and"));
    for (int i = 1; i <= numClauses; i++) {
        andBob.append(BSON("x" << BSON("$lt" << i << "$gte" << i)));
    }
    andBob.doneFast();
    return bob.obj();
}

static const NamespaceStringOrUUID kDefaultTestNss =
    NamespaceStringOrUUID{NamespaceString::createNamespaceString_forTest("testDB.testColl")};
class QueryStatsStoreTest : public ServiceContextTest {
public:
    static std::pair<std::unique_ptr<Key>, boost::intrusive_ptr<ExpressionContextForTest>>
    makeFindKeyAndExpCtx(BSONObj filter) {
        auto expCtx = make_intrusive<ExpressionContextForTest>();
        auto fcr = std::make_unique<FindCommandRequest>(kDefaultTestNss);
        fcr->setFilter(filter.getOwned());
        auto parsedFind = uassertStatusOK(parsed_find_command::parse(expCtx, {std::move(fcr)}));
        auto findShape = std::make_unique<query_shape::FindCmdShape>(*parsedFind, expCtx);
        auto key = std::make_unique<FindKey>(
            expCtx, *parsedFind->findCommandRequest, std::move(findShape), collectionType);
        return {std::move(key), expCtx};
    }

    // Returns a non-const key so it can be passed to the query stats write functions. Hash it with
    // absl::HashOf(*key): AbslHashValue is only overloaded for unique_ptr<const Key>.
    static std::unique_ptr<Key> makeFindKeyFromQuery(BSONObj filter) {
        return makeFindKeyAndExpCtx(std::move(filter)).first;
    }

    // Like makeFindKeyFromQuery, but also returns the entry's SHA256 keyHash, for tests that build
    // a QueryStatsEntry directly and must supply the hash.
    static std::pair<std::unique_ptr<const Key>, std::string> makeFindKeyAndHashFromQuery(
        BSONObj filter) {
        auto [key, expCtx] = makeFindKeyAndExpCtx(std::move(filter));
        auto userVisibleHash = computeUserVisibleHash(expCtx->getOperationContext(), *key);
        return {std::move(key), std::move(userVisibleHash)};
    }

    static std::unique_ptr<Key> makePairedIntervalKey() {
        auto expCtx = make_intrusive<ExpressionContextForTest>();
        auto fcr = std::make_unique<FindCommandRequest>(kDefaultTestNss);
        fcr->setFilter(BSON("pairedInterval" << 1));
        auto parsedFind = uassertStatusOK(parsed_find_command::parse(expCtx, {std::move(fcr)}));
        auto shape = std::make_unique<query_shape::FindCmdShape>(*parsedFind, expCtx);
        return std::make_unique<FindKey>(
            expCtx, *parsedFind->findCommandRequest, std::move(shape), collectionType);
    }

    // Like makeFindKeyAndHashFromQuery, but sets 'hint' on the find request.
    static std::pair<std::unique_ptr<const Key>, std::string> makeHintedFindKeyAndHash(
        BSONObj filter, BSONObj hint) {
        auto expCtx = make_intrusive<ExpressionContextForTest>();
        auto fcr = std::make_unique<FindCommandRequest>(kDefaultTestNss);
        fcr->setFilter(filter.getOwned());
        fcr->setHint(hint.getOwned());
        auto parsedFind = uassertStatusOK(parsed_find_command::parse(expCtx, {std::move(fcr)}));
        auto findShape = std::make_unique<query_shape::FindCmdShape>(*parsedFind, expCtx);
        auto key = std::make_unique<FindKey>(
            expCtx, *parsedFind->findCommandRequest, std::move(findShape), collectionType);
        auto userVisibleHash = computeUserVisibleHash(expCtx->getOperationContext(), *key);
        return {std::move(key), std::move(userVisibleHash)};
    }

    static constexpr auto collectionType = query_shape::CollectionType::kCollection;
    BSONObj makeQueryStatsKeyFindRequest(const FindCommandRequest& fcr,
                                         const boost::intrusive_ptr<ExpressionContext>& expCtx,
                                         bool applyHmac) {
        auto fcrCopy = std::make_unique<FindCommandRequest>(fcr);
        auto parsedFind = uassertStatusOK(parsed_find_command::parse(expCtx, {std::move(fcrCopy)}));
        auto findShape = std::make_unique<query_shape::FindCmdShape>(*parsedFind, expCtx);
        FindKey findKey(
            expCtx, *parsedFind->findCommandRequest, std::move(findShape), collectionType);
        query_shape::SerializationOptions opts =
            query_shape::SerializationOptions::kDebugShapeAndMarkIdentifiers_FOR_TEST;
        if (!applyHmac) {
            opts.transformIdentifiers = false;
            opts.transformIdentifiersCallback = opts.defaultHmacStrategy;
        }
        return findKey.toBson(
            expCtx->getOperationContext(), opts, SerializationContext::stateDefault());
    }

    BSONObj makeQueryStatsKeyAggregateRequest(AggregateCommandRequest acr,
                                              const Pipeline& pipeline,
                                              const boost::intrusive_ptr<ExpressionContext>& expCtx,
                                              query_shape::LiteralSerializationPolicy literalPolicy,
                                              bool applyHmac = false) {
        auto aggShape = std::make_unique<query_shape::AggCmdShape>(
            acr, acr.getNamespace(), pipeline.getInvolvedCollections(), pipeline, expCtx);
        auto aggKey = std::make_unique<AggKey>(
            expCtx, acr, std::move(aggShape), pipeline.getInvolvedCollections(), collectionType);

        query_shape::SerializationOptions opts =
            query_shape::SerializationOptions::kMarkIdentifiers_FOR_TEST;
        opts.literalPolicy = literalPolicy;
        if (!applyHmac) {
            opts.transformIdentifiers = false;
            opts.transformIdentifiersCallback = opts.defaultHmacStrategy;
        }
        return aggKey->toBson(
            expCtx->getOperationContext(), opts, SerializationContext::stateDefault());
    }
};

TEST_F(QueryStatsStoreTest, BasicUsage) {
    auto opCtx = makeOperationContext();
    auto& queryStatsStore = getQueryStatsStore(opCtx.get());

    auto getMetrics = [&](BSONObj query) {
        auto key = makeFindKeyFromQuery(query);
        auto lookupResult = queryStatsStore.lookup(absl::HashOf(*key));
        ASSERT_OK(lookupResult);
        return *lookupResult.getValue();
    };

    auto collectMetrics = [&](BSONObj query) {
        auto [key, userVisibleHash] = makeFindKeyAndHashFromQuery(query);
        auto lookupHash = absl::HashOf(key);
        auto lookupResult = queryStatsStore.lookup(lookupHash);
        if (!lookupResult.isOK()) {
            queryStatsStore.put(lookupHash,
                                QueryStatsEntry{std::move(key), std::move(userVisibleHash)});
            lookupResult = queryStatsStore.lookup(lookupHash);
        }
        auto metrics = lookupResult.getValue();
        metrics->execCount += 1;
        metrics->lastExecutionMicros += 123456;
    };

    auto query1 = BSON("query" << 1 << "xEquals" << 42);
    // same value, different instance (tests hashing & equality)
    auto query1x = BSON("query" << 1 << "xEquals" << 42);
    auto query2 = BSON("query" << 2 << "yEquals" << 43);

    collectMetrics(query1);
    collectMetrics(query1);
    collectMetrics(query1x);
    collectMetrics(query2);

    ASSERT_EQ(getMetrics(query1).execCount, 3);
    ASSERT_EQ(getMetrics(query1x).execCount, 3);
    ASSERT_EQ(getMetrics(query2).execCount, 1);

    auto collectMetricsWithLock = [&](BSONObj& filter) {
        auto key = makeFindKeyFromQuery(filter);
        auto [lookupResult, lock] = queryStatsStore.getWithPartitionLock(absl::HashOf(*key));
        ASSERT_OK(lookupResult);
        auto& metrics = *lookupResult.getValue();
        metrics.execCount += 1;
        metrics.lastExecutionMicros += 123456;
    };

    collectMetricsWithLock(query1x);
    collectMetricsWithLock(query2);

    ASSERT_EQ(getMetrics(query1).execCount, 4);
    ASSERT_EQ(getMetrics(query1x).execCount, 4);
    ASSERT_EQ(getMetrics(query2).execCount, 2);

    ASSERT_EQ(2, countAllEntries(queryStatsStore));
}

TEST_F(QueryStatsStoreTest, EvictionTest) {
    // This creates a queryStats store with a single partition to specifically test the eviction
    // behavior with very large queries.
    // Add an entry that is smaller than the max partition size.
    auto query = BSON("query" << 1 << "xEquals" << 42);
    auto [key, userVisibleHash] = makeFindKeyAndHashFromQuery(query);

    auto hash = absl::HashOf(key);
    QueryStatsEntry entry{std::move(key), std::move(userVisibleHash)};
    const size_t cacheSize = QueryStatsStoreEntryBudgetor{}(hash, entry) + 100;
    const auto numPartitions = 1;
    QueryStatsStore queryStatsStore{cacheSize, numPartitions};

    queryStatsStore.put(hash, std::move(entry));
    ASSERT_EQ(countAllEntries(queryStatsStore), 1);

    // We'll do this again later so save this as a helper function.
    auto addLargeEntry = [&](auto& queryStatsStore) {
        // Add an entry that is larger than the max partition size to the non-empty partition. This
        // should evict both entries, the first small entry written to the partition and the current
        // too large entry we wish to write to the partition. The reason is because entries are
        // evicted from the partition in order of least recently used. Thus, the small entry will be
        // evicted first but the partition will still be over budget so the final, too large entry
        // will also be evicted.
        auto opCtx = makeOperationContext();
        auto fcr = std::make_unique<FindCommandRequest>(kDefaultTestNss);
        fcr->setLet(BSON("var" << 2));
        fcr->setFilter(fromjson("{$expr: [{$eq: ['$a', '$$var']}]}"));
        fcr->setProjection(fromjson("{varIs: '$$var'}"));
        fcr->setLimit(5);
        fcr->setSkip(2);
        fcr->setBatchSize(25);
        fcr->setMaxTimeMS(1000);
        fcr->setNoCursorTimeout(false);
        opCtx->setComment(BSON("comment" << " foo bar baz"));
        fcr->setSingleBatch(false);
        fcr->setAllowDiskUse(false);
        fcr->setAllowPartialResults(true);
        fcr->setAllowDiskUse(false);
        fcr->setShowRecordId(true);
        fcr->setMirrored(true);
        fcr->setHint(BSON("z" << 1 << "c" << 1));
        fcr->setMax(BSON("z" << 25));
        fcr->setMin(BSON("z" << 80));
        fcr->setSort(BSON("sortVal" << 1 << "otherSort" << -1));
        auto expCtx = ExpressionContextBuilder{}.fromRequest(opCtx.get(), *fcr).build();
        auto parsedFind = uassertStatusOK(parsed_find_command::parse(expCtx, {std::move(fcr)}));
        auto findShape = std::make_unique<query_shape::FindCmdShape>(*parsedFind, expCtx);

        auto largeKey = std::make_unique<query_stats::FindKey>(
            expCtx, *parsedFind->findCommandRequest, std::move(findShape), collectionType);
        auto lookupHash = absl::HashOf(largeKey);
        auto userVisibleHash = computeUserVisibleHash(opCtx.get(), *largeKey);
        queryStatsStore.put(lookupHash,
                            QueryStatsEntry{std::move(largeKey), std::move(userVisibleHash)});
    };

    addLargeEntry(queryStatsStore);
    ASSERT_EQ(countAllEntries(queryStatsStore), 0);

    // This creates a queryStats store where each partition has a max size of 500 bytes.
    QueryStatsStore queryStatsStoreTwo{/*cacheSize=*/cacheSize * 3, /*numPartitions=*/3};
    // Adding a queryStats store entry that is smaller than the overal cache size but larger
    // than a single partition max size, will cause an eviction. testMetrics is larger than 500
    // bytes and thus over budget for the partitions of this cache.
    addLargeEntry(queryStatsStoreTwo);
    ASSERT_EQ(countAllEntries(queryStatsStoreTwo), 0);
}

TEST_F(QueryStatsStoreTest, RecordErrorCodeBasic) {
    auto query = BSON("query" << 1);
    auto [key, userVisibleHash] = makeFindKeyAndHashFromQuery(query);
    QueryStatsEntry entry{std::move(key), std::move(userVisibleHash)};
    entry.recordErrorCode(ErrorCodes::BadValue);

    ASSERT_EQ(entry.execCountErrored, 1);
    ASSERT_EQ(entry.recentErrors.size(), 1);
    auto [code, stats] = *entry.recentErrors.begin();
    ASSERT_EQ(code, ErrorCodes::BadValue);
    ASSERT_EQ(stats.count, 1);
}

TEST_F(QueryStatsStoreTest, CaptureMetricsOmitsUnmeasuredInterruptCPU) {
    auto opCtx = makeOperationContext();
    OpDebug::AdditiveMetrics metrics;
    metrics.overdueInterruptApproxMax = Milliseconds{100};

    const auto snapshot = captureMetrics(opCtx.get(), 0, metrics);

    ASSERT_EQ(snapshot.overdueInterruptApproxMax, Milliseconds{100});
    ASSERT_FALSE(snapshot.cpuTimeAtMaxInterruptDelinquency);
}

TEST_F(QueryStatsStoreTest, CaptureMetricsPreservesMeasuredZeroInterruptCPU) {
    auto opCtx = makeOperationContext();
    OpDebug::AdditiveMetrics metrics;
    metrics.overdueInterruptApproxMax = Milliseconds{100};
    metrics.cpuTimeAtMaxInterruptDelinquency = Microseconds{0};

    const auto snapshot = captureMetrics(opCtx.get(), 0, metrics);

    ASSERT(snapshot.cpuTimeAtMaxInterruptDelinquency);
    ASSERT_EQ(*snapshot.cpuTimeAtMaxInterruptDelinquency, Microseconds{0});
}

TEST_F(QueryStatsStoreTest, CaptureMetricsPreservesNonzeroInterruptCPU) {
    auto opCtx = makeOperationContext();
    OpDebug::AdditiveMetrics metrics;
    metrics.overdueInterruptApproxMax = Milliseconds{100};
    metrics.cpuTimeAtMaxInterruptDelinquency = Microseconds{2};

    const auto snapshot = captureMetrics(opCtx.get(), 0, metrics);

    ASSERT(snapshot.cpuTimeAtMaxInterruptDelinquency);
    ASSERT_EQ(*snapshot.cpuTimeAtMaxInterruptDelinquency, Microseconds{2});
}

TEST_F(QueryStatsStoreTest, CaptureMetricsNormalizesNegativeCPUTime) {
    auto opCtx = makeOperationContext();
    OpDebug::AdditiveMetrics metrics;
    metrics.cpuNanos = Nanoseconds{-2};

    const auto snapshot = captureMetrics(opCtx.get(), 0, metrics);

    ASSERT_EQ(snapshot.cpuTime, Nanoseconds{-1});
}

TEST_F(QueryStatsStoreTest, CaptureMetricsUsesUnsupportedCPUSentinelWhenMissing) {
    auto opCtx = makeOperationContext();
    OpDebug::AdditiveMetrics metrics;
    metrics.cpuNanos = boost::none;

    const auto snapshot = captureMetrics(opCtx.get(), 0, metrics);

    ASSERT_EQ(snapshot.cpuTime, Nanoseconds{-1});
}

TEST_F(QueryStatsStoreTest, WorstInterruptIntervalKeepsPairWhenShorterWallHasMoreCPU) {
    // A shorter wall interval with more CPU must not replace the longer interval's pair.
    auto opCtx = makeOperationContext();
    auto key = makePairedIntervalKey();
    const auto hash = absl::HashOf(*key);
    QueryStatsSnapshot snapshot{};
    snapshot.overdueInterruptApproxMax = Milliseconds{100};
    snapshot.cpuTimeAtMaxInterruptDelinquency = Microseconds{2};
    writeQueryStats(opCtx.get(), hash, std::move(key), snapshot);
    snapshot.overdueInterruptApproxMax = Milliseconds{50};
    snapshot.cpuTimeAtMaxInterruptDelinquency = Microseconds{190};
    writeQueryStats(opCtx.get(), hash, makePairedIntervalKey(), snapshot);

    auto lookup = getQueryStatsStore(opCtx.get()).lookup(hash);
    ASSERT_OK(lookup);
    const auto& metrics = lookup.getValue()->queryExecStats;
    ASSERT_EQ(metrics.overdueInterruptApproxMaxMillis.getMax(), 100);
    ASSERT_EQ(*metrics.cpuTimeAtMaxInterruptDelinquency, Microseconds{2});

    const auto result = lookup.getValue()->toBSON(/*buildSubsections=*/true);
    const auto queryExec = result["queryExec"].Obj();
    ASSERT_EQ(queryExec["overdueInterruptApproxMaxMillis"]["max"].Long(), 100);
    ASSERT_EQ(queryExec["cpuTimeAtMaxInterruptDelinquencyMicros"].Long(), 2);
}

TEST_F(QueryStatsStoreTest, WorstInterruptIntervalLongerWallWithoutCPUClearsCompanion) {
    // A longer wall interval replaces both fields, even when it has no CPU measurement.
    auto opCtx = makeOperationContext();
    auto key = makePairedIntervalKey();
    const auto hash = absl::HashOf(*key);
    QueryStatsSnapshot snapshot{};
    snapshot.overdueInterruptApproxMax = Milliseconds{100};
    snapshot.cpuTimeAtMaxInterruptDelinquency = Microseconds{2};
    writeQueryStats(opCtx.get(), hash, std::move(key), snapshot);
    snapshot.overdueInterruptApproxMax = Milliseconds{200};
    snapshot.cpuTimeAtMaxInterruptDelinquency = boost::none;
    writeQueryStats(opCtx.get(), hash, makePairedIntervalKey(), snapshot);

    auto lookup = getQueryStatsStore(opCtx.get()).lookup(hash);
    ASSERT_OK(lookup);
    const auto& metrics = lookup.getValue()->queryExecStats;
    ASSERT_EQ(metrics.overdueInterruptApproxMaxMillis.getMax(), 200);
    ASSERT_FALSE(metrics.cpuTimeAtMaxInterruptDelinquency);

    const auto result = lookup.getValue()->toBSON(/*buildSubsections=*/true);
    const auto queryExec = result["queryExec"].Obj();
    ASSERT_EQ(queryExec["overdueInterruptApproxMaxMillis"]["max"].Long(), 200);
    ASSERT_FALSE(queryExec.hasField("cpuTimeAtMaxInterruptDelinquencyMicros"));
}

TEST_F(QueryStatsStoreTest, RecordErrorCodeUpdatesExistingEntry) {
    auto query = BSON("query" << 1);
    auto [key, userVisibleHash] = makeFindKeyAndHashFromQuery(query);
    QueryStatsEntry entry{std::move(key), std::move(userVisibleHash)};

    entry.recordErrorCode(ErrorCodes::BadValue);
    entry.recordErrorCode(ErrorCodes::BadValue);

    ASSERT_EQ(entry.execCountErrored, 2);
    ASSERT_EQ(entry.recentErrors.size(), 1);
    auto [code, stats] = *entry.recentErrors.begin();
    ASSERT_EQ(code, ErrorCodes::BadValue);
    ASSERT_EQ(stats.count, 2);
}

TEST_F(QueryStatsStoreTest, RecordErrorCodeEvictsLeastRecentlySeen) {
    // Pin the bound to the lowest value the knob's validator accepts, so that the eviction path is
    // exercised with a configuration production could actually run with.
    const size_t maxRecentErrors = 5;
    unittest::ServerParameterGuard maxErrorCodes("internalQueryStatsMaxErrorCodesPerShape",
                                                 static_cast<int>(maxRecentErrors));

    auto query = BSON("query" << 1);
    auto [key, userVisibleHash] = makeFindKeyAndHashFromQuery(query);
    QueryStatsEntry entry{std::move(key), std::move(userVisibleHash)};

    entry.recordErrorCode(ErrorCodes::BadValue);
    entry.recordErrorCode(ErrorCodes::MaxTimeMSExpired);
    entry.recordErrorCode(ErrorCodes::NoSuchKey);
    entry.recordErrorCode(ErrorCodes::Unauthorized);
    entry.recordErrorCode(ErrorCodes::HostUnreachable);
    // A sixth distinct code should evict BadValue, since it is the least-recently-seen.
    entry.recordErrorCode(ErrorCodes::NetworkTimeout);

    ASSERT_EQ(entry.recentErrors.size(), maxRecentErrors);
    // execCountErrored still reflects all 6 errors.
    ASSERT_EQ(entry.execCountErrored, 6);

    ASSERT_FALSE(entry.recentErrors.hasKey(ErrorCodes::BadValue));
    ASSERT_TRUE(entry.recentErrors.hasKey(ErrorCodes::MaxTimeMSExpired));
    ASSERT_TRUE(entry.recentErrors.hasKey(ErrorCodes::NoSuchKey));
    ASSERT_TRUE(entry.recentErrors.hasKey(ErrorCodes::Unauthorized));
    ASSERT_TRUE(entry.recentErrors.hasKey(ErrorCodes::HostUnreachable));
    ASSERT_TRUE(entry.recentErrors.hasKey(ErrorCodes::NetworkTimeout));

    // Re-recording the evicted code does not merge with its pre-eviction count.
    entry.recordErrorCode(ErrorCodes::BadValue);
    ASSERT_EQ(entry.execCountErrored, 7);
    ASSERT_EQ(entry.recentErrors.size(), maxRecentErrors);
    auto [code, stats] = *entry.recentErrors.begin();
    ASSERT_EQ(code, ErrorCodes::BadValue);
    ASSERT_EQ(stats.count, 1);
}

TEST_F(QueryStatsStoreTest, UpdateStatisticsGatesErrorCollectionBehindFeatureFlag) {
    auto opCtx = makeOperationContext();

    QueryStatsSnapshot erroredSnapshot{};
    erroredSnapshot.errorCode = ErrorCodes::BadValue;

    // With the flag disabled, the error is ignored: the error-related counters stay untouched and
    // the execution is counted as a success. This keeps flag-off behavior unchanged, since without
    // error tracking a cursor's stats are written on dispose with no record of a failed request on
    // it.
    {
        unittest::ServerParameterGuard errorsEnabled("featureFlagQueryStatsErrors", false);
        auto query = BSON("query" << 1 << "flagDisabled" << 1);
        auto key = makeFindKeyFromQuery(query);
        auto keyHash = absl::HashOf(*key);
        query_stats::writeQueryStats(opCtx.get(), keyHash, std::move(key), erroredSnapshot);

        auto& queryStatsStore = getQueryStatsStore(opCtx.get());
        auto lookupResult = queryStatsStore.lookup(keyHash);
        ASSERT_OK(lookupResult);
        auto& entry = *lookupResult.getValue();
        ASSERT_EQ(entry.execCount, 1);
        ASSERT_EQ(entry.execCountErrored, 0);
        ASSERT_TRUE(entry.recentErrors.empty());
    }

    // With the flag enabled, an errored execution increments 'execCountErrored' and records the
    // error code.
    {
        unittest::ServerParameterGuard errorsEnabled("featureFlagQueryStatsErrors", true);
        auto query = BSON("query" << 1 << "flagEnabled" << 1);
        auto keyHash = [&] {
            auto key = makeFindKeyFromQuery(query);
            return absl::HashOf(*key);
        }();

        query_stats::writeQueryStats(
            opCtx.get(), keyHash, makeFindKeyFromQuery(query), erroredSnapshot);

        auto& queryStatsStore = getQueryStatsStore(opCtx.get());
        {
            auto lookupResult = queryStatsStore.lookup(keyHash);
            ASSERT_OK(lookupResult);
            auto& entry = *lookupResult.getValue();
            ASSERT_EQ(entry.execCount, 0);
            ASSERT_EQ(entry.execCountErrored, 1);
            ASSERT_EQ(entry.recentErrors.size(), 1);
            ASSERT_TRUE(entry.recentErrors.hasKey(ErrorCodes::BadValue));
        }
    }
}

TEST_F(QueryStatsStoreTest, WriteQueryStatsRecordsSupplementalMetrics) {
    // writeQueryStats() must apply supplemental metrics on both the insert and the update path.
    // Test catches scenarios where supplemental metrics isn't correctly copied or updated.
    auto opCtx = makeOperationContext();
    auto query = BSON("query" << 1);
    auto makeSupplementalMetrics = [](double optimizationTimeMicros) {
        std::vector<std::unique_ptr<SupplementalStatsEntry>> metrics;
        metrics.push_back(
            std::make_unique<OptimizerMetricsClassicStatsEntry>(optimizationTimeMicros));
        return metrics;
    };
    const auto keyHash = absl::HashOf(*makeFindKeyFromQuery(query));

    // The first write inserts a new entry; the second updates it.
    query_stats::writeQueryStats(opCtx.get(),
                                 keyHash,
                                 makeFindKeyFromQuery(query),
                                 QueryStatsSnapshot{},
                                 makeSupplementalMetrics(1));
    query_stats::writeQueryStats(opCtx.get(),
                                 keyHash,
                                 makeFindKeyFromQuery(query),
                                 QueryStatsSnapshot{},
                                 makeSupplementalMetrics(10));

    auto lookupResult = getQueryStatsStore(opCtx.get()).lookup(keyHash);
    ASSERT_OK(lookupResult);
    auto& entry = *lookupResult.getValue();
    ASSERT_TRUE(entry.supplementalStatsMap.get());
    // A metric dropped on either path shows up as an 'updateCount' of 1 instead of 2.
    ASSERT_BSONOBJ_EQ(fromjson(R"({
        "Classic": {
            "updateCount": 2,
            "optimizationTimeMicros": {
                "sum": 11,
                "max": 10,
                "min": 1,
                "sumOfSquares": {"$numberDecimal": "101.0000000000000000000000000000"}
            }
        }
    })"),
                      entry.supplementalStatsMap->toBSON());
}

class KeyHashIndexTest : public QueryStatsStoreTest {
public:
    static void insert(KeyHashIndex& index, const std::string& keyHash, std::size_t storeKey) {
        index._insert(keyHash, storeKey);
    }

    static bool hasHash(KeyHashIndex& index, const std::string& keyHash) {
        return index._lookup(keyHash).has_value();
    }

    static bool hasKey(KeyHashIndex& index, const std::string& keyHash, std::size_t storeKey) {
        auto storeKeys = index._lookup(keyHash);
        return storeKeys && storeKeys->contains(storeKey);
    }

    static void erase(KeyHashIndex& index, const std::string& keyHash, std::size_t storeKey) {
        index._erase(keyHash, storeKey);
    }

    static size_t numUserVisibleHashes(const KeyHashIndex& index) {
        return index._numUserVisibleHashes_forTest();
    }

    static size_t numMappings(KeyHashIndex& index) {
        return index._numMappings_forTest();
    }
};

TEST_F(KeyHashIndexTest, BasicOps) {
    // 'KeyHashIndex' maps the user-visible SHA256 keyHash (base64) to the set of absl::HashOf store
    // keys indexed under it.
    KeyHashIndex index{/*numPartitions*/ 4};

    const std::string userVisibleHashA(64, 'a');
    const std::string userVisibleHashB(64, 'b');

    // Unknown lookups return none.
    ASSERT_FALSE(hasHash(index, userVisibleHashA));

    insert(index, userVisibleHashA, /*storeKey*/ 111);
    insert(index, userVisibleHashB, /*storeKey*/ 222);

    ASSERT_TRUE(hasKey(index, userVisibleHashA, 111));
    ASSERT_TRUE(hasKey(index, userVisibleHashB, 222));
    ASSERT_EQ(numUserVisibleHashes(index), 2);

    // A second store key under the same keyHash coexists (1:N).
    insert(index, userVisibleHashA, /*storeKey*/ 333);
    ASSERT_TRUE(hasKey(index, userVisibleHashA, 111));
    ASSERT_TRUE(hasKey(index, userVisibleHashA, 333));
    ASSERT_EQ(numUserVisibleHashes(index), 2);
    // The two store keys under 'userVisibleHashA' are two mappings under one keyHash.
    ASSERT_EQ(numMappings(index), 3);

    // Erasing removes only the given store key.
    erase(index, userVisibleHashA, 111);
    ASSERT_FALSE(hasKey(index, userVisibleHashA, 111));
    ASSERT_TRUE(hasKey(index, userVisibleHashA, 333));

    // Erasing the last store key under a keyHash drops the keyHash entirely.
    erase(index, userVisibleHashA, 333);
    ASSERT_FALSE(hasHash(index, userVisibleHashA));
    ASSERT_TRUE(hasHash(index, userVisibleHashB));

    // Erasing an absent key is a no-op.
    erase(index, userVisibleHashA, 999);
    ASSERT_TRUE(hasHash(index, userVisibleHashB));
    ASSERT_EQ(numUserVisibleHashes(index), 1);
}

namespace {

/**
 * Inserts an entry for 'key' into 'manager's store under 'storeKey', caching 'userVisibleHash' on
 * the entry, so the store and the keyHash index are populated together.
 */
void insertEntryWithKeyHash(QueryStatsStoreManager& manager,
                            std::unique_ptr<const Key> key,
                            std::size_t storeKey,
                            const std::string& userVisibleHash) {
    auto& store = manager.getQueryStatsStore();
    auto&& [statusWithMetrics, partitionLock] = store.getWithPartitionLock(storeKey);
    store.put(storeKey, QueryStatsEntry(std::move(key), userVisibleHash), partitionLock);
}

/**
 * Adds an entry for the find shape 'filter' produces to 'manager's store, so the store
 * and the keyHash index are populated together. Returns its userVisibleHash and store key.
 */
std::pair<std::string, std::size_t> insertIndexedEntry(QueryStatsStoreManager& manager,
                                                       OperationContext* opCtx,
                                                       BSONObj filter) {
    auto key = QueryStatsStoreTest::makeFindKeyFromQuery(std::move(filter));
    const auto userVisibleHash = computeUserVisibleHash(opCtx, *key);
    const std::size_t storeKey = absl::HashOf(*key);
    insertEntryWithKeyHash(manager, std::move(key), storeKey, userVisibleHash);
    return {userVisibleHash, storeKey};
}

/**
 * Whether 'userVisibleHash' resolves to 'storeKey' through the manager's keyHash index.
 */
bool isIndexed(QueryStatsStoreManager& manager,
               const std::string& userVisibleHash,
               std::size_t storeKey) {
    const auto locations = manager.findStoreKeysByUserHash({userVisibleHash});
    return locations.size() == 1 && locations[0].second == storeKey;
}

/**
 * All store keys 'userVisibleHash' resolves to, sorted.
 */
std::vector<std::size_t> resolvedStoreKeys(QueryStatsStoreManager& manager,
                                           const std::string& userVisibleHash) {
    std::vector<std::size_t> storeKeys;
    for (const auto& location : manager.findStoreKeysByUserHash({userVisibleHash})) {
        storeKeys.push_back(location.second);
    }
    std::sort(storeKeys.begin(), storeKeys.end());
    return storeKeys;
}

}  // namespace

TEST_F(QueryStatsStoreTest, KeyHashIndexRetainsEntriesRetainedByResetSize) {
    QueryStatsStoreManager manager{/*cacheSize*/ 100000, /*numPartitions*/ 4};
    auto opCtx = makeOperationContext();

    // insertIndexedEntry() populates the store and the index together.
    const auto [userVisibleHash, storeKey] =
        insertIndexedEntry(manager, opCtx.get(), BSON("a" << 1));
    ASSERT_EQ(countAllEntries(manager.getQueryStatsStore()), 1);
    ASSERT_TRUE(isIndexed(manager, userVisibleHash, storeKey));

    // Growing the store evicts nothing.
    manager.resetSize(200000);
    ASSERT_EQ(countAllEntries(manager.getQueryStatsStore()), 1);
    ASSERT_TRUE(isIndexed(manager, userVisibleHash, storeKey));
    ASSERT_EQ(manager.numUserVisibleHashes_forTest(), 1);
}

TEST_F(QueryStatsStoreTest, KeyHashIndexPrunedForEntriesEvictedByResetSize) {
    QueryStatsStoreManager manager{/*cacheSize*/ 100000, /*numPartitions*/ 1};
    auto opCtx = makeOperationContext();

    const auto [userVisibleHash, storeKey] =
        insertIndexedEntry(manager, opCtx.get(), BSON("a" << 1));
    ASSERT_TRUE(isIndexed(manager, userVisibleHash, storeKey));

    // A budget of zero evicts everything, so reset()'s evictions erase the mapping from the index
    // through the store's eviction listener.
    manager.resetSize(0);
    ASSERT_EQ(countAllEntries(manager.getQueryStatsStore()), 0);
    ASSERT_FALSE(isIndexed(manager, userVisibleHash, storeKey));
    ASSERT_EQ(manager.numUserVisibleHashes_forTest(), 0);
}

TEST_F(QueryStatsStoreTest, KeyHashIndexResolvesAndEvictsMultipleStoreKeysPerKeyHash) {
    // One partition so both store keys resolve under it.
    QueryStatsStoreManager manager{/*cacheSize*/ 100000, /*numPartitions*/ 1};

    // An object-valued '$hint' is redacted in the representative shape (the keyHash) but hashed raw
    // into the store key, so these two finds share a keyHash yet land on different store keys.
    auto [keyA, userVisibleHashA] =
        makeHintedFindKeyAndHash(BSON("a" << 1), BSON("$hint" << BSON("x" << 1)));
    auto [keyB, userVisibleHashB] =
        makeHintedFindKeyAndHash(BSON("a" << 1), BSON("$hint" << BSON("y" << 1)));

    ASSERT_EQ(userVisibleHashA, userVisibleHashB);
    const std::size_t storeKeyA = absl::HashOf(*keyA);
    const std::size_t storeKeyB = absl::HashOf(*keyB);
    ASSERT_NE(storeKeyA, storeKeyB);

    insertEntryWithKeyHash(manager, std::move(keyA), storeKeyA, userVisibleHashA);
    insertEntryWithKeyHash(manager, std::move(keyB), storeKeyB, userVisibleHashA);
    ASSERT_EQ(countAllEntries(manager.getQueryStatsStore()), 2);

    // The one keyHash resolves to both store keys, and the index holds a single keyHash.
    auto expected = std::vector<std::size_t>{storeKeyA, storeKeyB};
    std::sort(expected.begin(), expected.end());
    ASSERT_EQ(resolvedStoreKeys(manager, userVisibleHashA), expected);
    ASSERT_EQ(manager.numUserVisibleHashes_forTest(), 1);

    // Evicting one store key leaves the other under the same keyHash.
    manager.getQueryStatsStore().remove(storeKeyA);
    ASSERT_EQ(resolvedStoreKeys(manager, userVisibleHashA), (std::vector<std::size_t>{storeKeyB}));
    ASSERT_EQ(manager.numUserVisibleHashes_forTest(), 1);

    // Evicting the last store key drops the keyHash from the index, so this resolves to nothing.
    manager.getQueryStatsStore().remove(storeKeyB);
    ASSERT_TRUE(manager.findStoreKeysByUserHash({userVisibleHashA}).empty());
    ASSERT_EQ(manager.numUserVisibleHashes_forTest(), 0);
}

TEST_F(QueryStatsStoreTest, EvictionKeepsLocalManagerIndexInSync) {
    // Fill a local manager's store past its budget so entries are evicted; the keyHash index must
    // shrink in lockstep. The manager under test is local (not the service decoration), so an
    // eviction that reached a global manager would leave the index over-counted.
    QueryStatsStoreManager manager{/*cacheSize*/ 20000, /*numPartitions*/ 1};
    auto opCtx = makeOperationContext();

    for (int i = 0; i < 200; ++i) {
        insertIndexedEntry(manager, opCtx.get(), BSON("field" << i));
    }

    // Enough inserts must have been evicted for the equality assertion to be meaningful.
    ASSERT_LT(countAllEntries(manager.getQueryStatsStore()), 200);
    ASSERT_EQ(manager.numMappings_forTest(),
              static_cast<size_t>(countAllEntries(manager.getQueryStatsStore())));
}

TEST_F(QueryStatsStoreTest, KeyHashIndexDisabledByKnob) {
    // The shared knob defaults to on; keep the guard explicit so this test still covers the
    // disabled path.
    unittest::ServerParameterGuard knobGuard("internalQueryStatsMatchPushdownOptimizationEnabled",
                                             false);
    QueryStatsStoreManager manager{/*cacheSize*/ 100000, /*numPartitions*/ 4};
    auto opCtx = makeOperationContext();

    const auto [userVisibleHash, storeKey] =
        insertIndexedEntry(manager, opCtx.get(), BSON("a" << 1));
    insertIndexedEntry(manager, opCtx.get(), BSON("b" << 1));

    // The store fills normally but no mapping is maintained, so nothing resolves.
    ASSERT_EQ(countAllEntries(manager.getQueryStatsStore()), 2);
    ASSERT_EQ(manager.numUserVisibleHashes_forTest(), 0);
    ASSERT_TRUE(manager.findStoreKeysByUserHash({userVisibleHash}).empty());
}

TEST_F(QueryStatsStoreTest, InsertedEntryCachesKeyHash) {
    QueryStatsStoreManager manager{/*cacheSize*/ 100000, /*numPartitions*/ 4};
    auto opCtx = makeOperationContext();

    // insertIndexedEntry() computes the userVisibleHash once; the stored entry must cache the same
    // value so $queryStats output and index erasure reuse it rather than recompute it.
    const auto [userVisibleHash, storeKey] =
        insertIndexedEntry(manager, opCtx.get(), BSON("a" << 1));
    auto&& [entryStatus, partitionLock] =
        manager.getQueryStatsStore().getWithPartitionLock(storeKey);
    ASSERT_OK(entryStatus.getStatus());
    const auto& entry = *entryStatus.getValue();
    ASSERT_EQ(entry.userVisibleHash, userVisibleHash);
}

TEST_F(QueryStatsStoreTest, CursorDisposeRecordsErrorAndDropsMetrics) {
    unittest::ServerParameterGuard errorsEnabled("featureFlagQueryStatsErrors", true);

    auto opCtx = makeOperationContext();

    OpDebug::AdditiveMetrics metrics;
    metrics.executionTime = Microseconds(500);
    metrics.nreturned = 3;

    // An errored cursor records its error but not its metrics, since metrics from a failed
    // execution would skew the success metrics (e.g. a cursor that fails early would pull execution
    // time down).
    auto key = makeFindKeyFromQuery(BSON("query" << 1 << "dispose" << "errored"));
    auto keyHash = absl::HashOf(*key);
    query_stats::writeQueryStatsOnCursorDisposeOrKill(opCtx.get(),
                                                      keyHash,
                                                      std::move(key),
                                                      false /* isChangeStreamQuery */,
                                                      boost::none,
                                                      metrics,
                                                      ErrorCodes::MaxTimeMSExpired);

    auto lookupResult = getQueryStatsStore(opCtx.get()).lookup(keyHash);
    ASSERT_OK(lookupResult);
    auto& entry = *lookupResult.getValue();
    ASSERT_EQ(entry.execCount, 0);
    ASSERT_EQ(entry.lastExecutionMicros, 0);
    ASSERT_EQ(entry.execCountErrored, 1);
    ASSERT_EQ(entry.recentErrors.size(), 1);
    ASSERT_TRUE(entry.recentErrors.hasKey(ErrorCodes::MaxTimeMSExpired));
}

TEST_F(QueryStatsStoreTest, CursorDisposeIgnoresErrorWhenFlagDisabled) {
    unittest::ServerParameterGuard errorsEnabled("featureFlagQueryStatsErrors", false);

    auto opCtx = makeOperationContext();

    OpDebug::AdditiveMetrics metrics;
    metrics.executionTime = Microseconds(500);

    // With the flag off, an errored cursor is recorded as a success. This keeps flag-off behavior
    // unchanged, since without error tracking a cursor's stats are written on dispose with no
    // record of a failed request on it.
    auto key = makeFindKeyFromQuery(BSON("query" << 1 << "dispose" << "flagOff"));
    auto keyHash = absl::HashOf(*key);
    query_stats::writeQueryStatsOnCursorDisposeOrKill(opCtx.get(),
                                                      keyHash,
                                                      std::move(key),
                                                      false /* isChangeStreamQuery */,
                                                      boost::none,
                                                      metrics,
                                                      ErrorCodes::MaxTimeMSExpired);

    auto lookupResult = getQueryStatsStore(opCtx.get()).lookup(keyHash);
    ASSERT_OK(lookupResult);
    auto& entry = *lookupResult.getValue();
    ASSERT_EQ(entry.execCount, 1);
    ASSERT_EQ(entry.lastExecutionMicros, 500);
    ASSERT_EQ(entry.execCountErrored, 0);
    ASSERT_TRUE(entry.recentErrors.empty());
}

TEST_F(QueryStatsStoreTest, RegisterRequestSkipsShapeExceedingMaxUserSize) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("testDB.testColl");
    FindCommandRequest fcr((NamespaceStringOrUUID(nss)));
    // This creates a query that is just below the 16 MB memory limit.
    int limit = 225500;
    fcr.setFilter(buildLargeAndFilter(limit));
    auto fcrCopy = std::make_unique<FindCommandRequest>(fcr);
    auto opCtx = makeOperationContext();
    auto expCtx = ExpressionContextBuilder{}.fromRequest(opCtx.get(), *fcrCopy).build();
    auto parsedFind = uassertStatusOK(parsed_find_command::parse(expCtx, {std::move(fcrCopy)}));

    QueryStatsStoreManager::getRateLimiter(opCtx->getServiceContext())
        .configureSampleBased(1000, 0);

    // The shapification process will bloat the input query over the 16 MB memory limit. Assert
    // that calling registerRequest() doesn't throw and that the opDebug isn't registered with a
    // key hash (thus metrics won't be tracked for this query).
    ASSERT_DOES_NOT_THROW(([&]() {
        auto statusWithShape =
            shape_helpers::tryMakeShape<query_shape::FindCmdShape>(*parsedFind, expCtx);
        if (statusWithShape.isOK()) {
            query_stats::registerRequest(opCtx.get(), nss, [&]() {
                return std::make_unique<query_stats::FindKey>(
                    expCtx,
                    *parsedFind->findCommandRequest,
                    std::move(statusWithShape.getValue()),
                    query_shape::CollectionType::kCollection);
            });
        }
    })());
    auto& opDebug = CurOp::get(*opCtx)->debug();
    ASSERT_EQ(opDebug.getQueryStatsInfo().keyHash, boost::none);
}

TEST_F(QueryStatsStoreTest, RegisterRequestSkipsKeyExceedingMaxUserSize) {
    // The shapified filter is under BSONObjMaxUserSize, but the full key exceeds it, so
    // registerRequest() must not record it.
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("testDB.testColl");
    FindCommandRequest fcr((NamespaceStringOrUUID(nss)));
    // ~100000 clauses shapify to a filter of ~7.5MB, which is under BSONObjMaxUserSize.
    fcr.setFilter(buildLargeAndFilter(100000));
    // Inflate the key with a large hint so the serialized key exceeds BSONObjMaxUserSize while the
    // query shape stays under it.
    BSONObjBuilder hintBob;
    for (int i = 0; i < 800000; i++) {
        hintBob.append("f" + std::to_string(i), 1);
    }
    fcr.setHint(hintBob.obj());
    auto fcrCopy = std::make_unique<FindCommandRequest>(fcr);
    auto opCtx = makeOperationContext();
    auto expCtx = ExpressionContextBuilder{}.fromRequest(opCtx.get(), *fcrCopy).build();
    auto parsedFind = uassertStatusOK(parsed_find_command::parse(expCtx, {std::move(fcrCopy)}));

    QueryStatsStoreManager::getRateLimiter(opCtx->getServiceContext())
        .configureSampleBased(1000, 0);

    auto statusWithShape =
        shape_helpers::tryMakeShape<query_shape::FindCmdShape>(*parsedFind, expCtx);
    ASSERT_OK(statusWithShape.getStatus());
    ASSERT_DOES_NOT_THROW(([&]() {
        query_stats::registerRequest(opCtx.get(), nss, [&]() {
            return std::make_unique<query_stats::FindKey>(expCtx,
                                                          *parsedFind->findCommandRequest,
                                                          std::move(statusWithShape.getValue()),
                                                          query_shape::CollectionType::kCollection);
        });
    })());
    ASSERT_EQ(CurOp::get(*opCtx)->debug().getQueryStatsInfo().keyHash, boost::none);
}

long long getNumQueryStatsStoreWriteErrors() {
    BSONObjBuilder builder;
    globalMetricTreeSet()[ClusterRole::None].appendTo(builder);
    return builder.obj()
        .getObjectField("metrics")
        .getObjectField("queryStats")["numQueryStatsStoreWriteErrors"]
        .safeNumberLong();
}

TEST_F(QueryStatsStoreTest, WriteQueryStatsSkipsKeyTooDeeplyNestedToBeReturned) {
    // A dotted projection path shapifies into one nested object per component, and the key adds 4
    // levels above it, so this path makes the serialized key exceed the hard BSON depth limit. Such
    // a key cannot be wrapped in a $queryStats reply, so writeQueryStats() must not store it.
    std::string path = "a0";
    for (int i = 1; i < 198; ++i) {
        path += ".a" + std::to_string(i);
    }

    auto opCtx = makeOperationContext();
    AggregateCommandRequest acr(kDefaultTestNss.nss());
    auto rawPipeline = {BSON("$project" << BSON(path << 1))};
    acr.setPipeline(rawPipeline);
    auto expCtx = make_intrusive<ExpressionContextForTest>(kDefaultTestNss.nss());
    auto pipeline =
        pipeline_factory::makePipeline(rawPipeline, expCtx, pipeline_factory::kOptionsMinimal);
    auto aggShape = std::make_unique<query_shape::AggCmdShape>(
        acr, acr.getNamespace(), pipeline->getInvolvedCollections(), *pipeline, expCtx);
    auto key = std::make_unique<AggKey>(
        expCtx, acr, std::move(aggShape), pipeline->getInvolvedCollections(), collectionType);
    const auto keyHash = absl::HashOf(*key);

    // Sanity check: the key exceeds the hard depth limit, not just the user-storage one.
    const auto keyBson =
        key->toBson(opCtx.get(),
                    query_shape::SerializationOptions::kRepresentativeQueryShapeSerializeOptions,
                    SerializationContext::stateDefault());
    ASSERT_EQ(validateBSON(keyBson).code(), ErrorCodes::Overflow);
    ASSERT_EQ(validateQueryStatsKeyBson(keyBson).code(), ErrorCodes::Overflow);

    const auto errorsBefore = getNumQueryStatsStoreWriteErrors();
    query_stats::writeQueryStats(opCtx.get(), keyHash, std::move(key), QueryStatsSnapshot{});

    ASSERT_EQ(countAllEntries(getQueryStatsStore(opCtx.get())), 0);
    ASSERT_EQ(getNumQueryStatsStoreWriteErrors(), errorsBefore + 1);
}

TEST_F(QueryStatsStoreTest, CorrectlyRedactsFindCommandRequestAllFields) {
    auto expCtx = make_intrusive<ExpressionContextForTest>();
    FindCommandRequest fcr(kDefaultTestNss);

    fcr.setFilter(BSON("a" << 1));

    auto key = makeQueryStatsKeyFindRequest(fcr, expCtx, true);

    ASSERT_BSONOBJ_EQ_AUTO(  // NOLINT
        R"({
            "queryShape": {
                "cmdNs": {
                    "db": "HASH<testDB>",
                    "coll": "HASH<testColl>"
                },
                "command": "find",
                "filter": {
                    "HASH<a>": {
                        "$eq": "?number"
                    }
                }
            },
            "collectionType": "collection"
        })",
        key);

    // Add sort.
    fcr.setSort(BSON("sortVal" << 1 << "otherSort" << -1));
    key = makeQueryStatsKeyFindRequest(fcr, expCtx, true);
    ASSERT_BSONOBJ_EQ_AUTO(  // NOLINT
        R"({
            "queryShape": {
                "cmdNs": {
                    "db": "HASH<testDB>",
                    "coll": "HASH<testColl>"
                },
                "command": "find",
                "filter": {
                    "HASH<a>": {
                        "$eq": "?number"
                    }
                },
                "sort": {
                    "HASH<sortVal>": 1,
                    "HASH<otherSort>": -1
                }
            },
            "collectionType": "collection"
        })",
        key);

    // Add inclusion projection.
    fcr.setProjection(BSON("e" << true << "f" << true));
    key = makeQueryStatsKeyFindRequest(fcr, expCtx, true);
    ASSERT_BSONOBJ_EQ_AUTO(  // NOLINT
        R"({
            "queryShape": {
                "cmdNs": {
                    "db": "HASH<testDB>",
                    "coll": "HASH<testColl>"
                },
                "command": "find",
                "filter": {
                    "HASH<a>": {
                        "$eq": "?number"
                    }
                },
                "projection": {
                    "HASH<e>": true,
                    "HASH<f>": true,
                    "HASH<_id>": true
                },
                "sort": {
                    "HASH<sortVal>": 1,
                    "HASH<otherSort>": -1
                }
            },
            "collectionType": "collection"
        })",
        key);

    // Add let.
    fcr.setLet(BSON("var1" << 1 << "var2"
                           << "const1"));
    key = makeQueryStatsKeyFindRequest(fcr, expCtx, true);
    ASSERT_BSONOBJ_EQ_AUTO(  // NOLINT
        R"({
            "queryShape": {
                "cmdNs": {
                    "db": "HASH<testDB>",
                    "coll": "HASH<testColl>"
                },
                "let": {
                    "HASH<var1>": "?number",
                    "HASH<var2>": "?string"
                },
                "command": "find",
                "filter": {
                    "HASH<a>": {
                        "$eq": "?number"
                    }
                },
                "projection": {
                    "HASH<e>": true,
                    "HASH<f>": true,
                    "HASH<_id>": true
                },
                "sort": {
                    "HASH<sortVal>": 1,
                    "HASH<otherSort>": -1
                }
            },
            "collectionType": "collection"
        })",
        key);

    // Add hinting fields.
    fcr.setHint(BSON("z" << 1 << "c" << 1));
    fcr.setMax(BSON("z" << 25));
    fcr.setMin(BSON("z" << 80));
    key = makeQueryStatsKeyFindRequest(fcr, expCtx, true);
    ASSERT_BSONOBJ_EQ_AUTO(  // NOLINT
        R"({
            "queryShape": {
                "cmdNs": {
                    "db": "HASH<testDB>",
                    "coll": "HASH<testColl>"
                },
                "let": {
                    "HASH<var1>": "?number",
                    "HASH<var2>": "?string"
                },
                "command": "find",
                "filter": {
                    "HASH<a>": {
                        "$eq": "?number"
                    }
                },
                "projection": {
                    "HASH<e>": true,
                    "HASH<f>": true,
                    "HASH<_id>": true
                },
                "max": {
                    "HASH<z>": "?number"
                },
                "min": {
                    "HASH<z>": "?number"
                },
                "sort": {
                    "HASH<sortVal>": 1,
                    "HASH<otherSort>": -1
                }
            },
            "collectionType": "collection",
            "hint": {
                "HASH<z>": 1,
                "HASH<c>": 1
            }
        })",
        key);

    // Add the literal redaction fields.
    fcr.setLimit(5);
    fcr.setSkip(2);
    fcr.setBatchSize(25);
    fcr.setMaxTimeMS(1000);
    fcr.setNoCursorTimeout(false);

    key = makeQueryStatsKeyFindRequest(fcr, expCtx, true);

    ASSERT_BSONOBJ_EQ_AUTO(  // NOLINT
        R"({
            "queryShape": {
                "cmdNs": {
                    "db": "HASH<testDB>",
                    "coll": "HASH<testColl>"
                },
                "let": {
                    "HASH<var1>": "?number",
                    "HASH<var2>": "?string"
                },
                "command": "find",
                "filter": {
                    "HASH<a>": {
                        "$eq": "?number"
                    }
                },
                "projection": {
                    "HASH<e>": true,
                    "HASH<f>": true,
                    "HASH<_id>": true
                },
                "max": {
                    "HASH<z>": "?number"
                },
                "min": {
                    "HASH<z>": "?number"
                },
                "sort": {
                    "HASH<sortVal>": 1,
                    "HASH<otherSort>": -1
                },
                "limit": "?number",
                "skip": "?number"
            },
            "collectionType": "collection",
            "hint": {
                "HASH<z>": 1,
                "HASH<c>": 1
            },
            "maxTimeMS": "?number",
            "noCursorTimeout": false,
            "batchSize": "?number"
        })",
        key);

    // Add the fields that shouldn't be hmacApplied.
    fcr.setSingleBatch(true);
    fcr.setAllowDiskUse(false);
    fcr.setAllowPartialResults(true);
    fcr.setAllowDiskUse(false);
    fcr.setShowRecordId(true);
    fcr.setMirrored(true);
    auto readPreference =
        BSON("mode" << "nearest"
                    << "tags" << BSON_ARRAY(BSON("some" << "tag") << BSON("some" << "other tag")));
    ReadPreferenceSetting::get(expCtx->getOperationContext()) =
        uassertStatusOK(ReadPreferenceSetting::fromInnerBSON(readPreference));
    key = makeQueryStatsKeyFindRequest(fcr, expCtx, true);

    ASSERT_BSONOBJ_EQ_AUTO(  // NOLINT
        R"({
            "queryShape": {
                "cmdNs": {
                    "db": "HASH<testDB>",
                    "coll": "HASH<testColl>"
                },
                "let": {
                    "HASH<var1>": "?number",
                    "HASH<var2>": "?string"
                },
                "command": "find",
                "filter": {
                    "HASH<a>": {
                        "$eq": "?number"
                    }
                },
                "projection": {
                    "HASH<e>": true,
                    "HASH<f>": true,
                    "HASH<_id>": true
                },
                "max": {
                    "HASH<z>": "?number"
                },
                "min": {
                    "HASH<z>": "?number"
                },
                "sort": {
                    "HASH<sortVal>": 1,
                    "HASH<otherSort>": -1
                },
                "limit": "?number",
                "skip": "?number",
                "singleBatch": true,
                "allowDiskUse": false,
                "showRecordId": true,
                "mirrored": true
            },
            "$readPreference": {
                "mode": "nearest",
                "tags": [ { "some": "other tag" }, { "some": "tag" } ]
            },
            "collectionType": "collection",
            "hint": {
                "HASH<z>": 1,
                "HASH<c>": 1
            },
            "maxTimeMS": "?number",
            "allowPartialResults": true,
            "noCursorTimeout": false,
            "batchSize": "?number"
        })",
        key);

    fcr.setAllowPartialResults(false);
    key = makeQueryStatsKeyFindRequest(fcr, expCtx, true);
    // Make sure that a false allowPartialResults is also accurately captured.
    ASSERT_BSONOBJ_EQ_AUTO(  // NOLINT
        R"({
            "queryShape": {
                "cmdNs": {
                    "db": "HASH<testDB>",
                    "coll": "HASH<testColl>"
                },
                "let": {
                    "HASH<var1>": "?number",
                    "HASH<var2>": "?string"
                },
                "command": "find",
                "filter": {
                    "HASH<a>": {
                        "$eq": "?number"
                    }
                },
                "projection": {
                    "HASH<e>": true,
                    "HASH<f>": true,
                    "HASH<_id>": true
                },
                "max": {
                    "HASH<z>": "?number"
                },
                "min": {
                    "HASH<z>": "?number"
                },
                "sort": {
                    "HASH<sortVal>": 1,
                    "HASH<otherSort>": -1
                },
                "limit": "?number",
                "skip": "?number",
                "singleBatch": true,
                "allowDiskUse": false,
                "showRecordId": true,
                "mirrored": true
            },
            "$readPreference": {
                "mode": "nearest",
                "tags": [ { "some": "other tag" }, { "some": "tag" } ]
            },
            "collectionType": "collection",
            "hint": {
                "HASH<z>": 1,
                "HASH<c>": 1
            },
            "maxTimeMS": "?number",
            "allowPartialResults": false,
            "noCursorTimeout": false,
            "batchSize": "?number"
        })",
        key);
}

TEST_F(QueryStatsStoreTest, CorrectlyRedactsTailableFindCommandRequest) {
    auto expCtx = make_intrusive<ExpressionContextForTest>();

    FindCommandRequest fcr(
        NamespaceStringOrUUID(NamespaceString::createNamespaceString_forTest("testDB.testColl")));
    fcr.setAwaitData(true);
    fcr.setTailable(true);
    fcr.setSort(BSON("$natural" << 1));
    auto key = makeQueryStatsKeyFindRequest(fcr, expCtx, true);
    ASSERT_BSONOBJ_EQ_AUTO(  // NOLINT
        R"({
            "queryShape": {
                "cmdNs": {
                    "db": "HASH<testDB>",
                    "coll": "HASH<testColl>"
                },
                "command": "find",
                "filter": {},
                "tailable": true,
                "awaitData": true
            },
            "collectionType": "collection",
            "hint": {
                "$natural": 1
            }
        })",
        key);
}

TEST_F(QueryStatsStoreTest, CorrectlyRedactsFindCommandRequestEmptyFields) {
    auto expCtx = make_intrusive<ExpressionContextForTest>();
    FindCommandRequest fcr(
        NamespaceStringOrUUID(NamespaceString::createNamespaceString_forTest("testDB.testColl")));
    fcr.setFilter(BSONObj());
    fcr.setSort(BSONObj());
    fcr.setProjection(BSONObj());

    auto hmacApplied = makeQueryStatsKeyFindRequest(fcr, expCtx, true);
    ASSERT_BSONOBJ_EQ_AUTO(  // NOLINT
        R"({
            "queryShape": {
                "cmdNs": {
                    "db": "HASH<testDB>",
                    "coll": "HASH<testColl>"
                },
                "command": "find",
                "filter": {}
            },
            "collectionType": "collection"
        })",
        hmacApplied);  // NOLINT (test auto-update)
}

TEST_F(QueryStatsStoreTest, CorrectlyRedactsHintsWithOptions) {
    auto expCtx = make_intrusive<ExpressionContextForTest>();
    FindCommandRequest fcr(
        NamespaceStringOrUUID(NamespaceString::createNamespaceString_forTest("testDB.testColl")));

    fcr.setFilter(BSON("b" << 1));
    fcr.setHint(BSON("z" << 1 << "c" << 1));
    fcr.setMax(BSON("z" << 25));
    fcr.setMin(BSON("z" << 80));

    auto key = makeQueryStatsKeyFindRequest(fcr, expCtx, false);

    ASSERT_BSONOBJ_EQ_AUTO(  // NOLINT
        R"({
            "queryShape": {
                "cmdNs": {
                    "db": "testDB",
                    "coll": "testColl"
                },
                "command": "find",
                "filter": {
                    "b": {
                        "$eq": "?number"
                    }
                },
                "max": {
                    "z": "?number"
                },
                "min": {
                    "z": "?number"
                }
            },
            "collectionType": "collection",
            "hint": {
                "z": 1,
                "c": 1
            }
        })",
        key);
    // Test with a string hint. Note that this is the internal representation of the string hint
    // generated at parse time.
    fcr.setHint(BSON("$hint" << "z"));

    key = makeQueryStatsKeyFindRequest(fcr, expCtx, false);
    ASSERT_BSONOBJ_EQ_AUTO(  // NOLINT
        R"({
            "queryShape": {
                "cmdNs": {
                    "db": "testDB",
                    "coll": "testColl"
                },
                "command": "find",
                "filter": {
                    "b": {
                        "$eq": "?number"
                    }
                },
                "max": {
                    "z": "?number"
                },
                "min": {
                    "z": "?number"
                }
            },
            "collectionType": "collection",
            "hint": {
                "$hint": "z"
            }
        })",
        key);

    fcr.setHint(BSON("z" << 1 << "c" << 1));
    key = makeQueryStatsKeyFindRequest(fcr, expCtx, true);
    ASSERT_BSONOBJ_EQ_AUTO(  // NOLINT
        R"({
            "queryShape": {
                "cmdNs": {
                    "db": "HASH<testDB>",
                    "coll": "HASH<testColl>"
                },
                "command": "find",
                "filter": {
                    "HASH<b>": {
                        "$eq": "?number"
                    }
                },
                "max": {
                    "HASH<z>": "?number"
                },
                "min": {
                    "HASH<z>": "?number"
                }
            },
            "collectionType": "collection",
            "hint": {
                "HASH<z>": 1,
                "HASH<c>": 1
            }
        })",
        key);

    // Test that $natural comes through unmodified.
    fcr.setHint(BSON("$natural" << -1));
    key = makeQueryStatsKeyFindRequest(fcr, expCtx, true);
    ASSERT_BSONOBJ_EQ_AUTO(  // NOLINT
        R"({
            "queryShape": {
                "cmdNs": {
                    "db": "HASH<testDB>",
                    "coll": "HASH<testColl>"
                },
                "command": "find",
                "filter": {
                    "HASH<b>": {
                        "$eq": "?number"
                    }
                },
                "max": {
                    "HASH<z>": "?number"
                },
                "min": {
                    "HASH<z>": "?number"
                }
            },
            "collectionType": "collection",
            "hint": {
                "$natural": -1
            }
        })",
        key);
}

TEST_F(QueryStatsStoreTest, DefinesLetVariables) {
    // Test that the expression context we use to apply hmac will understand the 'let' part of
    // the find command while parsing the other pieces of the command.

    // Note that this ExpressionContext will not have the let variables defined - we expect the
    // 'makeQueryStatsKey' call to do that.
    auto opCtx = makeOperationContext();
    auto tenantId = "010203040506070809AABBCC"sv;
    auto fcr = std::make_unique<FindCommandRequest>(
        NamespaceStringOrUUID(NamespaceString::createNamespaceString_forTest(
            TenantId::parseFromString(tenantId), "testDB.testColl")));
    fcr->setLet(BSON("var" << 2));
    fcr->setFilter(fromjson("{$expr: [{$eq: ['$a', '$$var']}]}"));
    fcr->setProjection(fromjson("{varIs: '$$var'}"));

    auto expCtx = make_intrusive<ExpressionContextForTest>(opCtx.get());
    expCtx->variables.seedVariablesWithLetParameters(
        expCtx.get(), *fcr->getLet(), [](const Expression* expr) {
            return expression::getDependencies(expr).hasNoRequirements();
        });
    auto hmacApplied = makeQueryStatsKeyFindRequest(*fcr, expCtx, false);
    ASSERT_BSONOBJ_EQ_AUTO(  // NOLINT
        R"({
            "queryShape": {
                "cmdNs": {
                    "db": "testDB",
                    "coll": "testColl"
                },
                "let": {
                    "var": "?number"
                },
                "command": "find",
                "filter": {
                    "$expr": [
                        {
                            "$eq": [
                                "$a",
                                "$$var"
                            ]
                        }
                    ]
                },
                "projection": {
                    "varIs": "$$var",
                    "_id": true
                }
            },
            "tenantId": "010203040506070809aabbcc",
            "collectionType": "collection"
        })",
        hmacApplied);

    hmacApplied = makeQueryStatsKeyFindRequest(*fcr, expCtx, true);
    ASSERT_BSONOBJ_EQ_AUTO(  // NOLINT
        R"({
            "queryShape": {
                "cmdNs": {
                    "db": "HASH<testDB>",
                    "coll": "HASH<testColl>"
                },
                "let": {
                    "HASH<var>": "?number"
                },
                "command": "find",
                "filter": {
                    "$expr": [
                        {
                            "$eq": [
                                "$HASH<a>",
                                "$$HASH<var>"
                            ]
                        }
                    ]
                },
                "projection": {
                    "HASH<varIs>": "$$HASH<var>",
                    "HASH<_id>": true
                }
            },
            "tenantId": "HASH<010203040506070809aabbcc>",
            "collectionType": "collection"
        })",
        hmacApplied);
}

TEST_F(QueryStatsStoreTest, CorrectlyTokenizesAggregateCommandRequestAllFieldsSimplePipeline) {
    auto expCtx = make_intrusive<ExpressionContextForTest>(kDefaultTestNss.nss());
    AggregateCommandRequest acr(kDefaultTestNss.nss());
    auto matchStage = fromjson(R"({
            $match: {
                foo: { $in: ["a", "b"] },
                bar: { $gte: { $date: "2022-01-01T00:00:00Z" } }
            }
        })");
    auto unwindStage = fromjson("{$unwind: '$x'}");
    auto groupStage = fromjson(R"({
            $group: {
                _id: "$_id",
                c: { $first: "$d.e" },
                f: { $sum: 1 }
            }
        })");
    auto limitStage = fromjson("{$limit: 10}");
    auto outStage = fromjson(R"({$out: 'outColl'})");
    auto rawPipeline = {matchStage, unwindStage, groupStage, limitStage, outStage};
    acr.setPipeline(rawPipeline);
    auto pipeline =
        pipeline_factory::makePipeline(rawPipeline, expCtx, pipeline_factory::kOptionsMinimal);

    auto shapified = makeQueryStatsKeyAggregateRequest(
        acr, *pipeline, expCtx, query_shape::LiteralSerializationPolicy::kToDebugTypeString, true);
    ASSERT_BSONOBJ_EQ_AUTO(  // NOLINT
        R"({
            "queryShape": {
                "cmdNs": {
                    "db": "HASH<testDB>",
                    "coll": "HASH<testColl>"
                },
                "command": "aggregate",
                "pipeline": [
                    {
                        "$match": {
                            "$and": [
                                {
                                    "HASH<foo>": {
                                        "$in": "?array<?string>"
                                    }
                                },
                                {
                                    "HASH<bar>": {
                                        "$gte": "?date"
                                    }
                                }
                            ]
                        }
                    },
                    {
                        "$unwind": {
                            "path": "$HASH<x>"
                        }
                    },
                    {
                        "$group": {
                            "_id": "$HASH<_id>",
                            "HASH<c>": {
                                "$first": "$HASH<d>.HASH<e>"
                            },
                            "HASH<f>": {
                                "$sum": "?number"
                            }
                        }
                    },
                    {
                        "$limit": "?number"
                    },
                    {
                        "$out": {
                            "coll": "HASH<outColl>",
                            "db": "HASH<testDB>"
                        }
                    }
                ]
            },
            "collectionType": "collection"
        })",
        shapified);

    // Add the fields that shouldn't be abstracted.
    acr.setAllowDiskUse(false);
    acr.setHint(BSON("z" << 1 << "c" << 1));
    acr.setCollation(BSON("locale" << "simple"));
    shapified = makeQueryStatsKeyAggregateRequest(
        acr, *pipeline, expCtx, query_shape::LiteralSerializationPolicy::kToDebugTypeString, true);
    ASSERT_BSONOBJ_EQ_AUTO(  // NOLINT
        R"({
            "queryShape": {
                "cmdNs": {
                    "db": "HASH<testDB>",
                    "coll": "HASH<testColl>"
                },
                "collation": {
                    "locale": "simple"
                },
                "command": "aggregate",
                "pipeline": [
                    {
                        "$match": {
                            "$and": [
                                {
                                    "HASH<foo>": {
                                        "$in": "?array<?string>"
                                    }
                                },
                                {
                                    "HASH<bar>": {
                                        "$gte": "?date"
                                    }
                                }
                            ]
                        }
                    },
                    {
                        "$unwind": {
                            "path": "$HASH<x>"
                        }
                    },
                    {
                        "$group": {
                            "_id": "$HASH<_id>",
                            "HASH<c>": {
                                "$first": "$HASH<d>.HASH<e>"
                            },
                            "HASH<f>": {
                                "$sum": "?number"
                            }
                        }
                    },
                    {
                        "$limit": "?number"
                    },
                    {
                        "$out": {
                            "coll": "HASH<outColl>",
                            "db": "HASH<testDB>"
                        }
                    }
                ],
                "allowDiskUse": false
            },
            "collectionType": "collection",
            "hint": {
                "HASH<z>": 1,
                "HASH<c>": 1
            }
        })",
        shapified);

    // Add let.
    acr.setLet(BSON("var1" << BSON("$literal" << "$foo") << "var2"
                           << "bar"));
    shapified = makeQueryStatsKeyAggregateRequest(
        acr, *pipeline, expCtx, query_shape::LiteralSerializationPolicy::kToDebugTypeString, true);
    ASSERT_BSONOBJ_EQ_AUTO(  // NOLINT
        R"({
            "queryShape": {
                "cmdNs": {
                    "db": "HASH<testDB>",
                    "coll": "HASH<testColl>"
                },
                "collation": {
                    "locale": "simple"
                },
                "let": {
                    "HASH<var1>": "?string",
                    "HASH<var2>": "?string"
                },
                "command": "aggregate",
                "pipeline": [
                    {
                        "$match": {
                            "$and": [
                                {
                                    "HASH<foo>": {
                                        "$in": "?array<?string>"
                                    }
                                },
                                {
                                    "HASH<bar>": {
                                        "$gte": "?date"
                                    }
                                }
                            ]
                        }
                    },
                    {
                        "$unwind": {
                            "path": "$HASH<x>"
                        }
                    },
                    {
                        "$group": {
                            "_id": "$HASH<_id>",
                            "HASH<c>": {
                                "$first": "$HASH<d>.HASH<e>"
                            },
                            "HASH<f>": {
                                "$sum": "?number"
                            }
                        }
                    },
                    {
                        "$limit": "?number"
                    },
                    {
                        "$out": {
                            "coll": "HASH<outColl>",
                            "db": "HASH<testDB>"
                        }
                    }
                ],
                "allowDiskUse": false
            },
            "collectionType": "collection",
            "hint": {
                "HASH<z>": 1,
                "HASH<c>": 1
            }
        })",
        shapified);

    // Add the fields that should be abstracted.
    auto cursorOptions = SimpleCursorOptions();
    cursorOptions.setBatchSize(10);
    acr.setCursor(cursorOptions);
    acr.setMaxTimeMS(500);
    acr.setBypassDocumentValidation(true);
    expCtx->getOperationContext()->setComment(BSON("comment" << "note to self"));
    shapified = makeQueryStatsKeyAggregateRequest(
        acr, *pipeline, expCtx, query_shape::LiteralSerializationPolicy::kToDebugTypeString, true);
    ASSERT_BSONOBJ_EQ_AUTO(  // NOLINT
        R"({
            "queryShape": {
                "cmdNs": {
                    "db": "HASH<testDB>",
                    "coll": "HASH<testColl>"
                },
                "collation": {
                    "locale": "simple"
                },
                "let": {
                    "HASH<var1>": "?string",
                    "HASH<var2>": "?string"
                },
                "command": "aggregate",
                "pipeline": [
                    {
                        "$match": {
                            "$and": [
                                {
                                    "HASH<foo>": {
                                        "$in": "?array<?string>"
                                    }
                                },
                                {
                                    "HASH<bar>": {
                                        "$gte": "?date"
                                    }
                                }
                            ]
                        }
                    },
                    {
                        "$unwind": {
                            "path": "$HASH<x>"
                        }
                    },
                    {
                        "$group": {
                            "_id": "$HASH<_id>",
                            "HASH<c>": {
                                "$first": "$HASH<d>.HASH<e>"
                            },
                            "HASH<f>": {
                                "$sum": "?number"
                            }
                        }
                    },
                    {
                        "$limit": "?number"
                    },
                    {
                        "$out": {
                            "coll": "HASH<outColl>",
                            "db": "HASH<testDB>"
                        }
                    }
                ],
                "allowDiskUse": false
            },
            "comment": "?string",
            "collectionType": "collection",
            "hint": {
                "HASH<z>": 1,
                "HASH<c>": 1
            },
            "maxTimeMS": "?number",
            "bypassDocumentValidation": true,
            "cursor": {
                "batchSize": "?number"
            }
        })",
        shapified);

    // Test again but with the representative query shape.
    shapified = makeQueryStatsKeyAggregateRequest(
        acr,
        *pipeline,
        expCtx,
        query_shape::LiteralSerializationPolicy::kToRepresentativeParseableValue,
        true);
    ASSERT_BSONOBJ_EQ_AUTO(  // NOLINT
        R"({
            "queryShape": {
                "cmdNs": {
                    "db": "HASH<testDB>",
                    "coll": "HASH<testColl>"
                },
                "collation": {
                    "locale": "simple"
                },
                "let": {
                    "HASH<var1>": {
                        "$const": "?"
                    },
                    "HASH<var2>": {
                        "$const": "?"
                    }
                },
                "command": "aggregate",
                "pipeline": [
                    {
                        "$match": {
                            "$and": [
                                {
                                    "HASH<foo>": {
                                        "$in": [
                                            "?"
                                        ]
                                    }
                                },
                                {
                                    "HASH<bar>": {
                                        "$gte": {"$date":"1970-01-01T00:00:00.000Z"}
                                    }
                                }
                            ]
                        }
                    },
                    {
                        "$unwind": {
                            "path": "$HASH<x>"
                        }
                    },
                    {
                        "$group": {
                            "_id": "$HASH<_id>",
                            "HASH<c>": {
                                "$first": "$HASH<d>.HASH<e>"
                            },
                            "HASH<f>": {
                                "$sum": {
                                    "$const": 1
                                }
                            }
                        }
                    },
                    {
                        "$limit": 1
                    },
                    {
                        "$out": {
                            "coll": "HASH<outColl>",
                            "db": "HASH<testDB>"
                        }
                    }
                ],
                "allowDiskUse": false
            },
            "comment": "?",
            "collectionType": "collection",
            "hint": {
                "HASH<z>": 1,
                "HASH<c>": 1
            },
            "maxTimeMS": 1,
            "bypassDocumentValidation": true,
            "cursor": {
                "batchSize": 1
            }
        })",
        shapified);
}

TEST_F(QueryStatsStoreTest, CorrectlyTokenizesAggregateCommandRequestEmptyFields) {
    auto expCtx = make_intrusive<ExpressionContextForTest>(kDefaultTestNss.nss());
    AggregateCommandRequest acr(kDefaultTestNss.nss());
    acr.setPipeline({});
    auto pipeline = pipeline_factory::makePipeline(
        std::vector<BSONObj>{}, expCtx, pipeline_factory::kOptionsMinimal);

    auto shapified = makeQueryStatsKeyAggregateRequest(
        acr, *pipeline, expCtx, query_shape::LiteralSerializationPolicy::kToDebugTypeString, true);
    ASSERT_BSONOBJ_EQ_AUTO(  // NOLINT
        R"({
            "queryShape": {
                "cmdNs": {
                    "db": "HASH<testDB>",
                    "coll": "HASH<testColl>"
                },
                "command": "aggregate",
                "pipeline": []
            },
            "collectionType": "collection"
        })",
        shapified);  // NOLINT (test auto-update)

    // Test again with the representative query shape.
    shapified = makeQueryStatsKeyAggregateRequest(
        acr,
        *pipeline,
        expCtx,
        query_shape::LiteralSerializationPolicy::kToRepresentativeParseableValue,
        true);
    ASSERT_BSONOBJ_EQ_AUTO(  // NOLINT
        R"({
            "queryShape": {
                "cmdNs": {
                    "db": "HASH<testDB>",
                    "coll": "HASH<testColl>"
                },
                "command": "aggregate",
                "pipeline": []
            },
            "collectionType": "collection"
        })",
        shapified);  // NOLINT (test auto-update)
}

TEST_F(QueryStatsStoreTest, AggKeyWithInternalOnlyExpressionIsSerializableByExternalClient) {
    // Because we now collect query stats for internal clients, we may end up trying to re-parse a
    // pipeline using an internal-client-only expression (i.e '$_internalIndexKey') when collecting
    // query stats. Collecting query stats is done via an external-client context, so we must not
    // apply the internal-client restriction to the stored shape.
    auto expCtx = make_intrusive<ExpressionContextForTest>(kDefaultTestNss.nss());
    AggregateCommandRequest acr(kDefaultTestNss.nss());
    auto rawPipeline = {fromjson(R"({
            $replaceRoot: {newRoot: {
                k: {$_internalIndexKey: {doc: '$$ROOT', spec: {key: {a: 1}, name: 'a_1'}}}
            }}
        })")};
    acr.setPipeline(rawPipeline);
    // The default test client has no transport session, so it counts as internal and this initial
    // parse is permitted.
    auto pipeline =
        pipeline_factory::makePipeline(rawPipeline, expCtx, pipeline_factory::kOptionsMinimal);

    auto aggShape = std::make_unique<query_shape::AggCmdShape>(
        acr, acr.getNamespace(), pipeline->getInvolvedCollections(), *pipeline, expCtx);

    // Assert the stored form explicitly, rather than relying on the constructor happening to
    // serialize the pipeline. This is all the shape retains: the Pipeline built above is discarded,
    // so what gets re-parsed below is this BSON and nothing else. Requesting the representative
    // options returns that stored copy directly, without a re-parse.
    auto stored = aggShape->toBson(
        expCtx->getOperationContext(),
        query_shape::SerializationOptions::kRepresentativeQueryShapeSerializeOptions,
        SerializationContext::stateDefault());
    ASSERT_BSONOBJ_EQ_AUTO(  // NOLINT (test auto-update)
        R"({
            "cmdNs": {
                "db": "testDB",
                "coll": "testColl"
            },
            "command": "aggregate",
            "pipeline": [
                {
                    "$replaceRoot": {
                        "newRoot": {
                            "k": {
                                "$_internalIndexKey": {
                                    "doc": "$$ROOT",
                                    "spec": {
                                        "key": {
                                            "a": 1
                                        },
                                        "name": "a_1"
                                    }
                                }
                            }
                        }
                    }
                }
            ]
        })",
        stored);

    auto aggKey = std::make_unique<AggKey>(
        expCtx, acr, std::move(aggShape), pipeline->getInvolvedCollections(), collectionType);

    // A client with a transport session and no internal tag is an external (user) client.
    auto readClient = getServiceContext()->getService()->makeClient(
        "external", transport::MockSession::create(/*tl=*/nullptr));
    auto readOpCtx = readClient->makeOperationContext();
    auto shapified =
        aggKey->toBson(readOpCtx.get(),
                       query_shape::SerializationOptions::kDebugShapeAndMarkIdentifiers_FOR_TEST,
                       SerializationContext::stateDefault());

    ASSERT_BSONOBJ_EQ_AUTO(  // NOLINT (test auto-update)
        R"({
            "queryShape": {
                "cmdNs": {
                    "db": "HASH<testDB>",
                    "coll": "HASH<testColl>"
                },
                "command": "aggregate",
                "pipeline": [
                    {
                        "$replaceRoot": {
                            "newRoot": {
                                "HASH<k>": {
                                    "$_internalIndexKey": {
                                        "doc": "$$ROOT",
                                        "spec": {
                                            "key": {
                                                "a": 1
                                            },
                                            "name": "a_1"
                                        }
                                    }
                                }
                            }
                        }
                    }
                ]
            },
            "collectionType": "collection"
        })",
        shapified);
}


TEST_F(QueryStatsStoreTest,
       CorrectlyTokenizesAggregateCommandRequestPipelineWithSecondaryNamespaces) {
    auto expCtx = make_intrusive<ExpressionContextForTest>(kDefaultTestNss.nss());
    auto nsToUnionWith = NamespaceString::createNamespaceString_forTest(
        expCtx->getNamespaceString().dbName(), "otherColl");
    expCtx->addResolvedNamespaces({nsToUnionWith});

    AggregateCommandRequest acr(kDefaultTestNss.nss());
    auto unionWithStage = fromjson(R"({
            $unionWith: {
                coll: "otherColl",
                pipeline: [{$match: {val: "foo"}}]
            }
        })");
    auto sortStage = fromjson("{$sort: {age: 1}}");
    auto rawPipeline = {unionWithStage, sortStage};
    acr.setPipeline(rawPipeline);
    auto pipeline =
        pipeline_factory::makePipeline(rawPipeline, expCtx, pipeline_factory::kOptionsMinimal);

    auto shapified = makeQueryStatsKeyAggregateRequest(
        acr, *pipeline, expCtx, query_shape::LiteralSerializationPolicy::kToDebugTypeString, true);
    ASSERT_BSONOBJ_EQ_AUTO(  // NOLINT
        R"({
            "queryShape": {
                "cmdNs": {
                    "db": "HASH<testDB>",
                    "coll": "HASH<testColl>"
                },
                "command": "aggregate",
                "pipeline": [
                    {
                        "$unionWith": {
                            "coll": "HASH<otherColl>",
                            "pipeline": [
                                {
                                    "$match": {
                                        "HASH<val>": {
                                            "$eq": "?string"
                                        }
                                    }
                                }
                            ]
                        }
                    },
                    {
                        "$sort": {
                            "HASH<age>": 1
                        }
                    }
                ]
            },
            "collectionType": "collection",
            "otherNss": [
                {
                    "db": "HASH<testDB>",
                    "coll": "HASH<otherColl>"
                }
            ]
        })",
        shapified);

    // Do the same thing with the representative query shape.
    shapified = makeQueryStatsKeyAggregateRequest(
        acr,
        *pipeline,
        expCtx,
        query_shape::LiteralSerializationPolicy::kToRepresentativeParseableValue,
        true);
    ASSERT_BSONOBJ_EQ_AUTO(  // NOLINT
        R"({
            "queryShape": {
                "cmdNs": {
                    "db": "HASH<testDB>",
                    "coll": "HASH<testColl>"
                },
                "command": "aggregate",
                "pipeline": [
                    {
                        "$unionWith": {
                            "coll": "HASH<otherColl>",
                            "pipeline": [
                                {
                                    "$match": {
                                        "HASH<val>": {
                                            "$eq": "?"
                                        }
                                    }
                                }
                            ]
                        }
                    },
                    {
                        "$sort": {
                            "HASH<age>": 1
                        }
                    }
                ]
            },
            "collectionType": "collection",
            "otherNss": [
                {
                    "db": "HASH<testDB>",
                    "coll": "HASH<otherColl>"
                }
            ]
        })",
        shapified);
}

BSONObj intMetricBson(int64_t sum, int64_t min, int64_t max, int64_t sumOfSquares) {
    return BSON("sum" << sum << "max" << max << "min" << min << "sumOfSquares" << sumOfSquares);
}

BSONObj boolMetricBson(int trueCount, int falseCount) {
    return BSON("true" << trueCount << "false" << falseCount);
}

BSONObj toBSON(AggregatedBool& ab) {
    BSONObjBuilder builder;
    ab.appendTo(builder, "b");
    return builder.obj();
}

template <typename T>
BSONObj toBSON(AggregatedMetric<T>& am) {
    BSONObjBuilder builder;
    am.appendTo(builder, "m");
    return builder.obj();
}

TEST(AggBool, Basic) {

    AggregatedBool ab;

    ASSERT_BSONOBJ_EQ(toBSON(ab), BSON("b" << boolMetricBson(0, 0)));

    // Test true is counted correctly
    ab.aggregate(true);
    ab.aggregate(true);

    ASSERT_BSONOBJ_EQ(toBSON(ab), BSON("b" << boolMetricBson(2, 0)));

    // Test false is counted correctly
    ab.aggregate(false);

    ASSERT_BSONOBJ_EQ(toBSON(ab), BSON("b" << boolMetricBson(2, 1)));
}

template <typename T>
void SumOfSquaresOverflowTest() {
    // Ensure sumOfSquares is initialized correctly.
    AggregatedMetric<T> aggMetric;
    Decimal128 res = toBSON(aggMetric).getObjectField("m").getField("sumOfSquares").Decimal();

    ASSERT_EQ(res, Decimal128());

    // Aggregating with the maximum int value does not overflow the sumOfSquares field.
    T maxVal = std::numeric_limits<T>::max();
    aggMetric.aggregate(maxVal);
    res = toBSON(aggMetric).getObjectField("m").getField("sumOfSquares").Decimal();

    ASSERT_EQ(res, Decimal128(maxVal).power(Decimal128(2.0)));

    // Combining with another large AggregatedMetric also does not overflow the sumOfSquares field.
    // Initialize the AggregatedMetrics with a value so the sum field does not overflow.
    AggregatedMetric<T> aggMetricToBeCombinedWith(maxVal / 2);
    AggregatedMetric<T> otherAggMetric(maxVal / 2);
    aggMetricToBeCombinedWith.combine(otherAggMetric);
    res = toBSON(aggMetricToBeCombinedWith).getObjectField("m").getField("sumOfSquares").Decimal();

    ASSERT_EQ(res, Decimal128(maxVal / 2).power(Decimal128(2.0)).multiply(Decimal128(2.0)));
}

TEST_F(QueryStatsStoreTest, SumOfSquaresOverflowInt64Test) {
    SumOfSquaresOverflowTest<int64_t>();
}

TEST_F(QueryStatsStoreTest, SumOfSquaresOverflowUInt64Test) {
    SumOfSquaresOverflowTest<uint64_t>();
}

TEST_F(QueryStatsStoreTest, SumOfSquaresOverflowDoubleTest) {
    SumOfSquaresOverflowTest<double>();
}

struct QueryStatsBSONParams {
    bool useSubsections = false;
    bool includeWriteMetrics = false;
    bool includeCBRMetrics = false;
    bool includeErrorMetrics = false;
    long long lastExecutionMicros = 0LL;
    long long execCount = 0LL;
    long long execCountErrored = 0LL;
    std::vector<BSONObj> errors = {};
    BSONObj hasSortStage = boolMetricBson(0, 0);
    BSONObj usedDisk = boolMetricBson(0, 0);
    BSONObj nMatched = intMetricBson(0, std::numeric_limits<int64_t>::max(), 0, 0);
    BSONObj nModified = intMetricBson(0, std::numeric_limits<int64_t>::max(), 0, 0);
    BSONObj nUpdateOps = intMetricBson(0, std::numeric_limits<int64_t>::max(), 0, 0);
    BSONObj nDeleteOps = intMetricBson(0, std::numeric_limits<int64_t>::max(), 0, 0);
    BSONObj nInsertOps = intMetricBson(0, std::numeric_limits<int64_t>::max(), 0, 0);
    BSONObj keysInserted = intMetricBson(0, std::numeric_limits<int64_t>::max(), 0, 0);
    BSONObj keysDeleted = intMetricBson(0, std::numeric_limits<int64_t>::max(), 0, 0);
    BSONObj planningTimeMicros = intMetricBson(0, std::numeric_limits<int64_t>::max(), 0, 0);
    CardinalityEstimationMethods cardinalityEstimationMethods;
    BSONObj nDocsSampled = intMetricBson(0, std::numeric_limits<int64_t>::max(), 0, 0);
    BSONObj peakTrackedMemBytes = intMetricBson(0, std::numeric_limits<int64_t>::max(), 0, 0);
    BSONObj clusterPeakTrackedMemBytes =
        intMetricBson(0, std::numeric_limits<int64_t>::max(), 0, 0);
    BSONObj planShapeCounters = BSONObj();
};

void verifyQueryStatsBSON(QueryStatsEntry& qse, const QueryStatsBSONParams& params = {}) {
    const BSONObj emptyIntMetric = intMetricBson(0, std::numeric_limits<int64_t>::max(), 0, 0);
    BSONObjBuilder testBuilder{};
    testBuilder.appendNumber("lastExecutionMicros", params.lastExecutionMicros)
        .appendNumber("execCount", params.execCount);

    if (params.includeErrorMetrics) {
        testBuilder.appendNumber("execCountErrored", params.execCountErrored);
        if (!params.errors.empty()) {
            BSONArrayBuilder errorsBuilder{testBuilder.subarrayStart("errors")};
            for (const auto& error : params.errors) {
                errorsBuilder.append(error);
            }
        }
    }

    testBuilder.append("totalExecMicros", emptyIntMetric)
        .append("cpuNanos", emptyIntMetric)
        .append("workingTimeMillis", emptyIntMetric);

    BSONObjBuilder* subsectionBuilder = &testBuilder;
    BSONObjBuilder cursorSection{};
    if (params.useSubsections) {
        subsectionBuilder = &cursorSection;
    }

    subsectionBuilder->append("firstResponseExecMicros", emptyIntMetric);

    BSONObjBuilder queryExecSection{};
    if (params.useSubsections) {
        testBuilder.append("cursor", subsectionBuilder->obj());
        subsectionBuilder = &queryExecSection;
    }

    subsectionBuilder->append("docsReturned", emptyIntMetric)
        .append("keysExamined", emptyIntMetric)
        .append("docsExamined", emptyIntMetric)
        .append("bytesRead", emptyIntMetric)
        .append("readTimeMicros", emptyIntMetric)
        .append("delinquentAcquisitions", emptyIntMetric)
        .append("totalAcquisitionDelinquencyMillis", emptyIntMetric)
        .append("maxAcquisitionDelinquencyMillis", emptyIntMetric)
        .append("totalTimeQueuedMicros", emptyIntMetric)
        .append("totalAdmissions", emptyIntMetric)
        .append("wasLoadShed", boolMetricBson(0, 0))
        .append("wasDeprioritized", boolMetricBson(0, 0))
        .append("wasMarkedNonDeprioritizable", boolMetricBson(0, 0))
        .append("numInterruptChecksPerSec", emptyIntMetric)
        .append("overdueInterruptApproxMaxMillis", emptyIntMetric)
        .append("peakTrackedMemBytes", params.peakTrackedMemBytes)
        .append("clusterPeakTrackedMemBytes", params.clusterPeakTrackedMemBytes);

    BSONObjBuilder queryPlannerSection{};
    if (params.useSubsections) {
        testBuilder.append("queryExec", subsectionBuilder->obj());
        subsectionBuilder = &queryPlannerSection;
    }

    subsectionBuilder->append("hasSortStage", params.hasSortStage)
        .append("usedDisk", params.usedDisk)
        .append("fromMultiPlanner", boolMetricBson(0, 0))
        .append("fromPlanCache", boolMetricBson(0, 0));

    if (!params.planShapeCounters.isEmpty()) {
        subsectionBuilder->append("planShapeCounters", params.planShapeCounters);
    }

    if (params.includeCBRMetrics) {
        subsectionBuilder->append("planningTimeMicros", params.planningTimeMicros);

        // Always add costBasedRanker section when CBR metrics are requested.
        BSONObjBuilder cbrBuilder(subsectionBuilder->subobjStart("costBasedRanker"));
        BSONObjBuilder methodsBuilder(cbrBuilder.subobjStart("cardinalityEstimationMethods"));

        CardinalityEstimationMethods ceMethods;
        ceMethods.setHistogram(params.cardinalityEstimationMethods.getHistogram().value_or(0));
        ceMethods.setSampling(params.cardinalityEstimationMethods.getSampling().value_or(0));
        ceMethods.setHeuristics(params.cardinalityEstimationMethods.getHeuristics().value_or(0));
        ceMethods.setMixed(params.cardinalityEstimationMethods.getMixed().value_or(0));
        ceMethods.setMetadata(params.cardinalityEstimationMethods.getMetadata().value_or(0));
        ceMethods.setCode(params.cardinalityEstimationMethods.getCode().value_or(0));
        ceMethods.setHyperLogLog(params.cardinalityEstimationMethods.getHyperLogLog().value_or(0));
        ceMethods.setMcvNdv(params.cardinalityEstimationMethods.getMcvNdv().value_or(0));
        ceMethods.serialize(&methodsBuilder);
        methodsBuilder.done();

        cbrBuilder.append("nDocsSampled", params.nDocsSampled);
        cbrBuilder.done();
    }

    if (params.useSubsections) {
        testBuilder.append("queryPlanner", subsectionBuilder->obj());
    }

    // TODO SERVER-109623 Remove includeWriteMetrics once all versions support the new write
    // metrics.
    if (params.includeWriteMetrics) {
        BSONObjBuilder writeSection{};
        writeSection.append("nMatched", params.nMatched)
            .append("nUpserted", emptyIntMetric)
            .append("nModified", params.nModified)
            .append("nDeleted", emptyIntMetric)
            .append("nInserted", emptyIntMetric)
            .append("nUpdateOps", params.nUpdateOps)
            .append("nDeleteOps", params.nDeleteOps)
            .append("nInsertOps", params.nInsertOps)
            .append("keysInserted", params.keysInserted)
            .append("keysDeleted", params.keysDeleted);

        testBuilder.append("writes", writeSection.obj());
    }

    testBuilder.append("firstSeenTimestamp", qse.firstSeenTimestamp)
        .append("latestSeenTimestamp", Date_t());

    ASSERT_BSONOBJ_EQ(qse.toBSON(params.useSubsections,
                                 params.includeWriteMetrics,
                                 params.includeCBRMetrics,
                                 params.includeErrorMetrics),
                      testBuilder.obj());
}

TEST_F(QueryStatsStoreTest, BasicDiskUsage) {
    // TODO SERVER-112150: Once all versions support feature flag QueryStatsMetricsSubsections,
    // removing testing both with and without subsections.
    for (bool useSubsections : {false, true}) {
        QueryStatsStore queryStatsStore{5000000, 1000};

        auto getMetrics = [&](BSONObj query) {
            auto key = makeFindKeyFromQuery(query);
            auto lookupResult = queryStatsStore.lookup(absl::HashOf(*key));
            ASSERT_OK(lookupResult);
            return *lookupResult.getValue();
        };

        auto collectMetricsBase = [&](BSONObj query) {
            auto [key, userVisibleHash] = makeFindKeyAndHashFromQuery(query);
            auto lookupHash = absl::HashOf(key);
            auto lookupResult = queryStatsStore.lookup(lookupHash);
            if (!lookupResult.isOK()) {
                queryStatsStore.put(lookupHash,
                                    QueryStatsEntry{std::move(key), std::move(userVisibleHash)});
                lookupResult = queryStatsStore.lookup(lookupHash);
            }

            return lookupResult.getValue();
        };
        auto query1 = BSON("query" << 1 << "xEquals" << 42);

        // Collect some metrics.
        {
            auto metrics = collectMetricsBase(query1);
            metrics->execCount += 1;
            metrics->lastExecutionMicros += 123456;
        }

        // Verify the serialization works correctly.
        {
            auto qse = getMetrics(query1);
            verifyQueryStatsBSON(qse,
                                 {
                                     .useSubsections = useSubsections,
                                     .includeWriteMetrics = false,
                                     .lastExecutionMicros = 123456LL,
                                     .execCount = 1LL,
                                 });
        }

        // Collect some metrics again but with booleans and write metrics.
        {
            auto metrics = collectMetricsBase(query1);
            metrics->execCount += 1;
            metrics->lastExecutionMicros += 123456;
            metrics->queryPlannerStats.usedDisk.aggregate(true);
            metrics->queryPlannerStats.hasSortStage.aggregate(false);
            metrics->queryExecStats.peakTrackedMemBytes.aggregate(2048);
            metrics->queryExecStats.clusterPeakTrackedMemBytes.aggregate(5000);
            metrics->writesStats.nMatched.aggregate(1);
            metrics->writesStats.nModified.aggregate(1);
            metrics->writesStats.nUpdateOps.aggregate(1);
            metrics->writesStats.nDeleteOps.aggregate(1);
            metrics->writesStats.keysInserted.aggregate(2);
            metrics->writesStats.keysDeleted.aggregate(3);
        }

        // With some boolean and write metrics.
        {
            auto qse2 = getMetrics(query1);
            verifyQueryStatsBSON(
                qse2,
                {
                    .useSubsections = useSubsections,
                    .includeWriteMetrics = true,
                    .lastExecutionMicros = 246912LL,
                    .execCount = 2LL,
                    .hasSortStage = boolMetricBson(0, 1),
                    .usedDisk = boolMetricBson(1, 0),
                    .nMatched = intMetricBson(1, 1, 1, 1),
                    .nModified = intMetricBson(1, 1, 1, 1),
                    .nUpdateOps = intMetricBson(1, 1, 1, 1),
                    .nDeleteOps = intMetricBson(1, 1, 1, 1),
                    .keysInserted = intMetricBson(2, 2, 2, 4),
                    .keysDeleted = intMetricBson(3, 3, 3, 9),
                    .peakTrackedMemBytes = intMetricBson(2048, 2048, 2048, 2048LL * 2048),
                    .clusterPeakTrackedMemBytes = intMetricBson(5000, 5000, 5000, 5000LL * 5000),
                });
        }
    }
}

TEST_F(QueryStatsStoreTest, BasicErrorMetricsBSON) {
    QueryStatsStore queryStatsStore{5000000, 1000};
    auto query1 = BSON("query" << 1);
    auto [key, userVisibleHash] = makeFindKeyAndHashFromQuery(query1);
    auto lookupHash = absl::HashOf(key);
    queryStatsStore.put(lookupHash, QueryStatsEntry{std::move(key), std::move(userVisibleHash)});
    auto lookupResult = queryStatsStore.lookup(lookupHash);
    ASSERT_OK(lookupResult);
    auto& entry = *lookupResult.getValue();

    // No errors recorded yet so 'errors' should be absent and 'execCountErrored' zero.
    verifyQueryStatsBSON(entry, {.includeErrorMetrics = true});

    // Defaults to 'includeErrorMetrics=false', so 'execCountErrored'/'errors' should be absent,
    // matching pre-existing toBSON() shape.
    ASSERT_FALSE(entry.toBSON().hasField("execCountErrored"));
    ASSERT_FALSE(entry.toBSON().hasField("errors"));

    entry.recordErrorCode(ErrorCodes::MaxTimeMSExpired);
    entry.recordErrorCode(ErrorCodes::MaxTimeMSExpired);
    const auto unnamedCode = static_cast<ErrorCodes::Error>(1234500);
    entry.recordErrorCode(unnamedCode);

    ASSERT_EQ(entry.recentErrors.size(), 2);
    auto it = entry.recentErrors.begin();

    ASSERT_EQ(it->first, unnamedCode);
    BSONObj unnamedErrorBson =
        BSON("code" << static_cast<int32_t>(unnamedCode) << "codeName"
                    << ErrorCodes::errorString(unnamedCode) << "count" << 1LL
                    << "latestSeenTimestamp" << it->second.latestSeenTimestamp);
    ++it;
    ASSERT_EQ(it->first, ErrorCodes::MaxTimeMSExpired);
    BSONObj namedErrorBson =
        BSON("code" << static_cast<int32_t>(ErrorCodes::MaxTimeMSExpired) << "codeName"
                    << ErrorCodes::errorString(ErrorCodes::MaxTimeMSExpired) << "count" << 2LL
                    << "latestSeenTimestamp" << it->second.latestSeenTimestamp);

    verifyQueryStatsBSON(entry,
                         {.includeErrorMetrics = true,
                          .execCountErrored = 3LL,
                          .errors = {unnamedErrorBson, namedErrorBson}});
}

TEST_F(QueryStatsStoreTest, BasicDiskUsageWithCBRMetrics) {
    // TODO SERVER-112150 Remove useSubsections.
    for (bool useSubsections : {false, true}) {
        QueryStatsStore queryStatsStore{5000000, 1000};

        auto getMetrics = [&](BSONObj query) {
            auto key = makeFindKeyFromQuery(query);
            auto lookupResult = queryStatsStore.lookup(absl::HashOf(*key));
            ASSERT_OK(lookupResult);
            return *lookupResult.getValue();
        };

        auto collectMetricsBase = [&](BSONObj query) {
            auto [key, userVisibleHash] = makeFindKeyAndHashFromQuery(query);
            auto lookupHash = absl::HashOf(key);
            auto lookupResult = queryStatsStore.lookup(lookupHash);
            if (!lookupResult.isOK()) {
                queryStatsStore.put(lookupHash,
                                    QueryStatsEntry{std::move(key), std::move(userVisibleHash)});
                lookupResult = queryStatsStore.lookup(lookupHash);
            }
            return lookupResult.getValue();
        };

        BSONObj query = BSON("query" << BSON("b" << 5));

        // Collect some metrics with planningTime and CE methods.
        {
            auto metrics = collectMetricsBase(query);
            metrics->execCount += 1;
            metrics->lastExecutionMicros += 100;
            metrics->queryPlannerStats.planningTimeMicros.aggregate(500);
            CardinalityEstimationMethods ceCounts;
            ceCounts.setHistogram(2);
            ceCounts.setSampling(1);
            metrics->queryPlannerStats.costBasedRankerStats.cardinalityEstimationMethods.aggregate(
                ceCounts);
            metrics->queryPlannerStats.costBasedRankerStats.nDocsSampled.aggregate(15);
        }

        {
            auto qse = getMetrics(query);
            CardinalityEstimationMethods expectedCE;
            expectedCE.setHistogram(2);
            expectedCE.setSampling(1);
            verifyQueryStatsBSON(qse,
                                 {
                                     .useSubsections = useSubsections,
                                     .includeWriteMetrics = false,
                                     .includeCBRMetrics = true,
                                     .lastExecutionMicros = 100LL,
                                     .execCount = 1LL,
                                     .planningTimeMicros = intMetricBson(500, 500, 500, 250000),
                                     .cardinalityEstimationMethods = expectedCE,
                                     .nDocsSampled = intMetricBson(15, 15, 15, 225),
                                 });
        }

        // Add more CE methods.
        {
            auto metrics = collectMetricsBase(query);
            metrics->execCount += 1;
            metrics->lastExecutionMicros += 200;
            metrics->queryPlannerStats.planningTimeMicros.aggregate(300);
            CardinalityEstimationMethods ceCounts;
            ceCounts.setHeuristics(1);
            ceCounts.setHistogram(1);
            metrics->queryPlannerStats.costBasedRankerStats.cardinalityEstimationMethods.aggregate(
                ceCounts);
        }

        {
            auto qse = getMetrics(query);
            CardinalityEstimationMethods expectedCE;
            expectedCE.setHistogram(3);
            expectedCE.setSampling(1);
            expectedCE.setHeuristics(1);
            verifyQueryStatsBSON(qse,
                                 {
                                     .useSubsections = useSubsections,
                                     .includeWriteMetrics = false,
                                     .includeCBRMetrics = true,
                                     .lastExecutionMicros = 300LL,  // 100 + 200
                                     .execCount = 2LL,
                                     .planningTimeMicros = intMetricBson(800, 300, 500, 340000),
                                     .cardinalityEstimationMethods = expectedCE,
                                     .nDocsSampled = intMetricBson(15, 15, 15, 225),
                                 });
        }
    }
}

TEST_F(QueryStatsStoreTest, PlanSelectionStrategyMetrics) {
    auto opCtx = makeOperationContext();
    const auto query = BSON("query" << 1 << "planSelectionStrategy" << 1);
    const auto keyHash = absl::HashOf(*makeFindKeyFromQuery(query));

    // Record one execution of the shape under the given plan selection strategy.
    const auto collect = [&](PlanSelectionStrategy strategy,
                             int64_t planningMicros,
                             uint64_t execMicros) {
        QueryStatsSnapshot snapshot{};
        snapshot.queryExec = Microseconds{static_cast<int64_t>(execMicros)};
        snapshot.planningTime = Microseconds{planningMicros};
        snapshot.planSelectionStrategy = strategy;
        query_stats::writeQueryStats(opCtx.get(), keyHash, makeFindKeyFromQuery(query), snapshot);
    };

    // Two executions planned by the multi-planner, then one served from the plan cache.
    collect(PlanSelectionStrategy::kMultiPlanner, 700, 2000);
    collect(PlanSelectionStrategy::kMultiPlanner, 900, 4000);
    collect(PlanSelectionStrategy::kCachedPlan, 0, 1000);

    auto lookupResult = getQueryStatsStore(opCtx.get()).lookup(keyHash);
    ASSERT_OK(lookupResult);
    auto& entry = *lookupResult.getValue();

    const auto& strategies = entry.queryPlannerStats.planSelectionStrategies;
    const auto& multiPlanner =
        strategies[static_cast<size_t>(PlanSelectionStrategy::kMultiPlanner)];
    ASSERT_EQ(multiPlanner.count, 2);
    ASSERT_EQ(multiPlanner.planningTimeMicros.getSum(), 1600);
    ASSERT_EQ(multiPlanner.planningTimeMicros.getMin(), 700);
    ASSERT_EQ(multiPlanner.planningTimeMicros.getMax(), 900);
    ASSERT_EQ(multiPlanner.totalExecMicros.getSum(), 6000);
    ASSERT_EQ(multiPlanner.totalExecMicros.getMin(), 2000);
    ASSERT_EQ(multiPlanner.totalExecMicros.getMax(), 4000);

    const auto& cachedPlan = strategies[static_cast<size_t>(PlanSelectionStrategy::kCachedPlan)];
    ASSERT_EQ(cachedPlan.count, 1);
    ASSERT_EQ(cachedPlan.planningTimeMicros.getSum(), 0);
    ASSERT_EQ(cachedPlan.totalExecMicros.getSum(), 1000);

    // A strategy that never selected a plan of this shape did not collect any stats.
    ASSERT_EQ(strategies[static_cast<size_t>(PlanSelectionStrategy::kCostBasedRanker)].count, 0);

    BSONObjBuilder expectedStrategies;
    {
        BSONObjBuilder multiPlannerBuilder{expectedStrategies.subobjStart("multiPlanning")};
        multiPlannerBuilder.append("count", 2LL);
        multiPlannerBuilder.append("planningTimeMicros",
                                   intMetricBson(1600, 700, 900, 700 * 700 + 900 * 900));
        multiPlannerBuilder.append("totalExecMicros",
                                   intMetricBson(6000, 2000, 4000, 2000 * 2000 + 4000 * 4000));
    }
    {
        BSONObjBuilder cachedPlanBuilder{expectedStrategies.subobjStart("cachedPlan")};
        cachedPlanBuilder.append("count", 1LL);
        cachedPlanBuilder.append("planningTimeMicros", intMetricBson(0, 0, 0, 0));
        cachedPlanBuilder.append("totalExecMicros", intMetricBson(1000, 1000, 1000, 1000 * 1000));
    }

    // The breakdown is serialized under 'planSelectionStrategy', with one sub-object per strategy
    // that actually selected a plan.
    const auto withCBRMetrics = entry.toBSON(/*buildSubsections=*/false,
                                             /*includeWriteMetrics=*/false,
                                             /*includeCBRMetrics=*/true);
    ASSERT_BSONOBJ_EQ(withCBRMetrics.getObjectField("planSelectionStrategy"),
                      expectedStrategies.obj());

    // It is gated behind the same flag as the rest of the CBR metrics.
    ASSERT_FALSE(entry
                     .toBSON(/*buildSubsections=*/false,
                             /*includeWriteMetrics=*/false,
                             /*includeCBRMetrics=*/false)
                     .hasField("planSelectionStrategy"));
}

TEST_F(QueryStatsStoreTest, BasicPlanShapeCounters) {
    using plan_shape_counters::AccessPathCounter;
    using plan_shape_counters::PlanShapeCounter;
    using plan_shape_counters::PlanShapeCounts;
    using plan_shape_counters::QsnNodeCounter;
    PlanShapeCounts collscan;
    collscan.increment(PlanShapeCounter::kCollscan);
    collscan.increment(QsnNodeCounter::kCollscanWithFilter);
    collscan.increment(AccessPathCounter::kCollscan);
    PlanShapeCounts ixscanFetch;
    ixscanFetch.increment(PlanShapeCounter::kIxscanFetch);
    ixscanFetch.increment(QsnNodeCounter::kIxscanNoFilter);
    ixscanFetch.increment(QsnNodeCounter::kFetchNoFilter);
    ixscanFetch.increment(AccessPathCounter::kIxscanFetch);
    ixscanFetch.increment(AccessPathCounter::kBtreeIxscan);
    for (bool useSubsections : {false, true}) {
        QueryStatsStore queryStatsStore{5000000, 1000};

        auto getMetrics = [&](BSONObj query) {
            auto key = makeFindKeyFromQuery(query);
            auto lookupResult = queryStatsStore.lookup(absl::HashOf(*key));
            ASSERT_OK(lookupResult);
            return *lookupResult.getValue();
        };

        auto collectMetricsBase = [&](BSONObj query) {
            auto [key, userVisibleHash] = makeFindKeyAndHashFromQuery(query);
            auto lookupHash = absl::HashOf(key);
            auto lookupResult = queryStatsStore.lookup(lookupHash);
            if (!lookupResult.isOK()) {
                queryStatsStore.put(lookupHash,
                                    QueryStatsEntry{std::move(key), std::move(userVisibleHash)});
                lookupResult = queryStatsStore.lookup(lookupHash);
            }
            return lookupResult.getValue();
        };

        BSONObj query = BSON("query" << BSON("a" << 1));

        // With no observed plan shapes, the planShapeCounters field is omitted entirely.
        {
            auto metrics = collectMetricsBase(query);
            metrics->execCount += 1;
            metrics->queryPlannerStats.planShapeCounters.add(PlanShapeCounts{});
        }
        {
            auto qse = getMetrics(query);
            verifyQueryStatsBSON(qse, {.useSubsections = useSubsections, .execCount = 1LL});
        }

        // Observed shapes accumulate and are reported, with zero-count shapes omitted.
        {
            auto metrics = collectMetricsBase(query);
            metrics->execCount += 1;
            metrics->queryPlannerStats.planShapeCounters.add(collscan);
            metrics->queryPlannerStats.planShapeCounters.add(collscan);
            metrics->queryPlannerStats.planShapeCounters.add(ixscanFetch);
        }
        {
            auto qse = getMetrics(query);
            verifyQueryStatsBSON(qse,
                                 {
                                     .useSubsections = useSubsections,
                                     .execCount = 2LL,
                                     .planShapeCounters = fromjson(R"({
                        patterns: {collscan: NumberLong(2), ixscanFetch: NumberLong(1)},
                        nodes: {
                            collscanWithFilter: NumberLong(2),
                            ixscanNoFilter: NumberLong(1),
                            fetchNoFilter: NumberLong(1)
                        },
                        accessPaths: {
                            collscan: NumberLong(2),
                            ixscanFetch: NumberLong(1),
                            btreeIxscan: NumberLong(1)
                        }
                    })"),
                                 });
        }
    }
}

TEST_F(QueryStatsStoreTest, InsertGroupIsOneExecutionWithOpCounts) {
    auto opCtx = makeOperationContext();
    // The store's aggregation is key-agnostic, so a find key stands in for the inserts' key.
    const auto query = BSON("insertGroup" << 1 << "oneExecution" << 1);
    const auto keyHash = absl::HashOf(*makeFindKeyFromQuery(query));
    auto lookupEntry = [&]() -> QueryStatsEntry& {
        auto lookupResult = getQueryStatsStore(opCtx.get()).lookup(keyHash);
        ASSERT_OK(lookupResult);
        return *lookupResult.getValue();
    };

    // A group of three insert ops, two of which write their document, measured as one execution.
    QueryStatsSnapshot firstGroup{};
    firstGroup.queryExec = Microseconds{91};
    firstGroup.firstResponseExec = Microseconds{91};
    firstGroup.cpuTime = Nanoseconds{900};
    firstGroup.workingTime = Milliseconds{9};
    firstGroup.keysInserted = 6;
    firstGroup.nInserted = 2;
    firstGroup.nInsertOps = 3;
    query_stats::writeQueryStats(opCtx.get(), keyHash, makeFindKeyFromQuery(query), firstGroup);
    {
        auto& entry = lookupEntry();
        // The group is one execution that inserted two of its three documents.
        ASSERT_EQ(entry.execCount, 1);
        ASSERT_BSONOBJ_EQ(toBSON(entry.writesStats.nInserted),
                          BSON("m" << intMetricBson(2, 2, 2, 4)));
        ASSERT_BSONOBJ_EQ(toBSON(entry.writesStats.nInsertOps),
                          BSON("m" << intMetricBson(3, 3, 3, 9)));

        // The group's measurements are added once.
        ASSERT_EQ(entry.lastExecutionMicros, 91);
        ASSERT_BSONOBJ_EQ(toBSON(entry.totalExecMicros),
                          BSON("m" << intMetricBson(91, 91, 91, 8281)));
        ASSERT_BSONOBJ_EQ(toBSON(entry.cursorStats.firstResponseExecMicros),
                          BSON("m" << intMetricBson(91, 91, 91, 8281)));
        ASSERT_BSONOBJ_EQ(toBSON(entry.cpuNanos),
                          BSON("m" << intMetricBson(900, 900, 900, 810000)));
        ASSERT_BSONOBJ_EQ(toBSON(entry.workingTimeMillis), BSON("m" << intMetricBson(9, 9, 9, 81)));
        ASSERT_BSONOBJ_EQ(toBSON(entry.writesStats.keysInserted),
                          BSON("m" << intMetricBson(6, 6, 6, 36)));
    }

    // One more insert op on the same shape that writes its document.
    QueryStatsSnapshot secondGroup{};
    secondGroup.queryExec = Microseconds{60};
    secondGroup.firstResponseExec = Microseconds{60};
    secondGroup.cpuTime = Nanoseconds{600};
    secondGroup.workingTime = Milliseconds{6};
    secondGroup.keysInserted = 2;
    secondGroup.nInserted = 1;
    secondGroup.nInsertOps = 1;
    query_stats::writeQueryStats(opCtx.get(), keyHash, makeFindKeyFromQuery(query), secondGroup);
    {
        auto& entry = lookupEntry();
        ASSERT_EQ(entry.execCount, 2);
        ASSERT_BSONOBJ_EQ(toBSON(entry.writesStats.nInserted),
                          BSON("m" << intMetricBson(3, 1, 2, 5)));
        ASSERT_BSONOBJ_EQ(toBSON(entry.writesStats.nInsertOps),
                          BSON("m" << intMetricBson(4, 1, 3, 10)));

        ASSERT_EQ(entry.lastExecutionMicros, 60);
        ASSERT_BSONOBJ_EQ(toBSON(entry.totalExecMicros),
                          BSON("m" << intMetricBson(151, 60, 91, 11881)));
        ASSERT_BSONOBJ_EQ(toBSON(entry.cursorStats.firstResponseExecMicros),
                          BSON("m" << intMetricBson(151, 60, 91, 11881)));
        ASSERT_BSONOBJ_EQ(toBSON(entry.cpuNanos),
                          BSON("m" << intMetricBson(1500, 600, 900, 1170000)));
        ASSERT_BSONOBJ_EQ(toBSON(entry.workingTimeMillis),
                          BSON("m" << intMetricBson(15, 6, 9, 117)));
        ASSERT_BSONOBJ_EQ(toBSON(entry.writesStats.keysInserted),
                          BSON("m" << intMetricBson(8, 2, 6, 40)));
    }
}

TEST_F(QueryStatsStoreTest, InsertGroupThatInsertsNothingIsStillRecorded) {
    auto opCtx = makeOperationContext();
    auto& queryStatsStore = getQueryStatsStore(opCtx.get());

    // Every insert of this group failed or was replayed by a retryable write, so the group
    // inserted nothing. It is still one execution, like an insert command whose documents all
    // fail.
    QueryStatsSnapshot noInserts{};
    noInserts.queryExec = Microseconds{50};
    noInserts.cpuTime = Nanoseconds{500};
    noInserts.workingTime = Milliseconds{5};
    noInserts.nInsertOps = 2;

    const auto query = BSON("noInsertsGroup" << 1);
    const auto keyHash = absl::HashOf(*makeFindKeyFromQuery(query));
    query_stats::writeQueryStats(opCtx.get(), keyHash, makeFindKeyFromQuery(query), noInserts);
    auto lookupResult = queryStatsStore.lookup(keyHash);
    ASSERT_OK(lookupResult);
    auto& entry = *lookupResult.getValue();
    ASSERT_EQ(entry.execCount, 1);
    ASSERT_BSONOBJ_EQ(toBSON(entry.writesStats.nInserted), BSON("m" << intMetricBson(0, 0, 0, 0)));
    ASSERT_BSONOBJ_EQ(toBSON(entry.writesStats.nInsertOps), BSON("m" << intMetricBson(2, 2, 2, 4)));
    ASSERT_BSONOBJ_EQ(toBSON(entry.totalExecMicros), BSON("m" << intMetricBson(50, 50, 50, 2500)));
}

TEST_F(QueryStatsStoreTest, SnapshotOutsideInsertGroupIsOneExecution) {
    auto opCtx = makeOperationContext();
    const auto query = BSON("outsideInsertGroup" << 1);
    const auto keyHash = absl::HashOf(*makeFindKeyFromQuery(query));

    // Outside an insert group, the snapshot is one execution and 'nInserted' is one observation.
    QueryStatsSnapshot snapshot{};
    snapshot.queryExec = Microseconds{40};
    snapshot.nInserted = 3;
    query_stats::writeQueryStats(opCtx.get(), keyHash, makeFindKeyFromQuery(query), snapshot);

    auto lookupResult = getQueryStatsStore(opCtx.get()).lookup(keyHash);
    ASSERT_OK(lookupResult);
    auto& entry = *lookupResult.getValue();
    ASSERT_EQ(entry.execCount, 1);
    ASSERT_BSONOBJ_EQ(toBSON(entry.writesStats.nInserted), BSON("m" << intMetricBson(3, 3, 3, 9)));
    ASSERT_BSONOBJ_EQ(toBSON(entry.totalExecMicros), BSON("m" << intMetricBson(40, 40, 40, 1600)));
    // Executions outside a bulkWrite insert group report no insert ops.
    ASSERT_BSONOBJ_EQ(toBSON(entry.writesStats.nInsertOps), BSON("m" << intMetricBson(0, 0, 0, 0)));
}

class AggregatedMetricTest : public unittest::Test {
public:
    template <typename T>
    BSONObj toBSON(std::string_view name, const AggregatedMetric<T>& m) {
        BSONObjBuilder bob;
        m.appendTo(bob, name);
        return bob.obj();
    }

    template <typename T>
    void doAggregateTest() {
        AggregatedMetric<T> m{};
        for (T x : {1, 2, 5})
            m.aggregate(x);
        ASSERT_BSONOBJ_EQ(toBSON("m", m), BSON("m" << intMetricBson(8, 1, 5, 30)));
    }
};

TEST_F(AggregatedMetricTest, WorksWithVariousIntegerTypes) {
    doAggregateTest<uint64_t>();
    doAggregateTest<uint32_t>();
    doAggregateTest<int64_t>();
    doAggregateTest<int32_t>();
}

}  // namespace mongo::query_stats
