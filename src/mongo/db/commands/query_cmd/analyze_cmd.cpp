// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/base/error_codes.h"
#include "mongo/base/status.h"
#include "mongo/base/status_with.h"
#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/auth/action_type.h"
#include "mongo/db/auth/authorization_session.h"
#include "mongo/db/client.h"
#include "mongo/db/commands.h"
#include "mongo/db/commands/server_status/histogram_server_status_metric.h"
#include "mongo/db/commands/server_status/server_status_metric.h"
#include "mongo/db/commands/test_commands_enabled.h"
#include "mongo/db/dbdirectclient.h"
#include "mongo/db/exec/document_value/document.h"
#include "mongo/db/exec/docval_to_sbeval.h"
#include "mongo/db/exec/shard_filterer_impl.h"
#include "mongo/db/feature_flag.h"
#include "mongo/db/field_ref.h"
#include "mongo/db/index_names.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/namespace_string_util.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/pipeline/expression.h"
#include "mongo/db/pipeline/expression_context_builder.h"
#include "mongo/db/pipeline/field_path.h"
#include "mongo/db/profile_settings.h"
#include "mongo/db/query/allowed_contexts.h"
#include "mongo/db/query/analyze_command_gen.h"
#include "mongo/db/query/collation/collation_spec.h"
#include "mongo/db/query/collation/collator_interface.h"
#include "mongo/db/query/compiler/ce/field_stats/field_stats.h"
#include "mongo/db/query/compiler/ce/field_stats/field_stats_builder.h"
#include "mongo/db/query/compiler/ce/field_stats/field_stats_gen.h"
#include "mongo/db/query/compiler/ce/field_stats/reservoir_sampler.h"
#include "mongo/db/query/compiler/ce/persistence/persistent_stats_config_gen.h"
#include "mongo/db/query/compiler/ce/persistence/psame_queue.h"
#include "mongo/db/query/compiler/ce/sampling/on_the_fly_sample_loader.h"
#include "mongo/db/query/compiler/ce/sampling/sample_manager.h"
#include "mongo/db/query/compiler/stats/ce_histogram.h"
#include "mongo/db/query/compiler/stats/max_diff.h"
#include "mongo/db/query/compiler/stats/scalar_histogram.h"
#include "mongo/db/query/compiler/stats/stats_catalog.h"
#include "mongo/db/query/compiler/stats/stats_for_histograms_gen.h"
#include "mongo/db/query/internal_plans.h"
#include "mongo/db/query/multiple_collection_accessor.h"
#include "mongo/db/query/plan_executor.h"
#include "mongo/db/query/plan_yield_policy.h"
#include "mongo/db/query/query_feature_flags_gen.h"
#include "mongo/db/query/query_knobs/query_knob_configuration.h"
#include "mongo/db/repl/oplog.h"
#include "mongo/db/server_options.h"
#include "mongo/db/service_context.h"
#include "mongo/db/shard_role/shard_catalog/clustered_collection_util.h"
#include "mongo/db/shard_role/shard_catalog/collection.h"
#include "mongo/db/shard_role/shard_catalog/db_raii.h"
#include "mongo/db/shard_role/shard_catalog/index_catalog.h"
#include "mongo/db/shard_role/shard_catalog/index_descriptor.h"
#include "mongo/db/shard_role/shard_role.h"
#include "mongo/db/stats/counters.h"
#include "mongo/db/version_context.h"
#include "mongo/logv2/log.h"
#include "mongo/platform/random.h"
#include "mongo/rpc/get_status_from_command_result_write_util.h"
#include "mongo/rpc/op_msg.h"
#include "mongo/stdx/unordered_set.h"
#include "mongo/transport/session.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/overloaded_visitor.h"
#include "mongo/util/scopeguard.h"
#include "mongo/util/str.h"
#include "mongo/util/string_map.h"
#include "mongo/util/time_support.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <boost/optional/optional.hpp>
#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQuery

namespace mongo {
namespace {

MONGO_FAIL_POINT_DEFINE(hangBeforePersistingFieldStats);
MONGO_FAIL_POINT_DEFINE(hangBeforeGeneratingSample);

// Total docs persisted across all analyze runs.
auto& analyzeDocsPersisted = *MetricBuilder<Counter64>{"query.analyze.sample.docsPersisted"};

// Sampling technique breakdown for how the sample was generated.
auto& analyzeByMethodRandom = *MetricBuilder<Counter64>{"query.analyze.sample.byMethod.random"};
auto& analyzeByMethodFullCollScan =
    *MetricBuilder<Counter64>{"query.analyze.sample.byMethod.fullCollScan"};

// Latency of analyze's sample statType path.
auto& analyzeMicros = *MetricBuilder<DurationCounter64<Microseconds>>{"commands.analyze.micros"};
// Histogram produces a vector bounds from 0.256 ms to 268000 ms (268 s)
auto& analyzeMicrosHistogram =
    *MetricBuilder<HistogramServerStatusMetric>{"commands.analyze.histograms.micros"}.bind(
        HistogramServerStatusMetric::computeBounds<uint64_t>(11, 256, 4));

// Histogram of pages persisted per analyze run. Bounds are 1 to 32 pages.
auto& analyzePagesHistogram =
    *MetricBuilder<HistogramServerStatusMetric>{"query.analyze.sample.histograms.pages"}.bind(
        HistogramServerStatusMetric::computeBounds<uint64_t>(6, 1, 2));

// Bytes persisted per analyze run, summed across all pages. Total and per-run. Bounds are 256
// bytes to ~268 MB.
auto& analyzeTotalBytesPersisted =
    *MetricBuilder<Counter64>{"query.analyze.sample.totalBytesPersisted"};
auto& analyzeBytesPersistedHistogram =
    *MetricBuilder<HistogramServerStatusMetric>{"query.analyze.sample.histograms.bytesPersisted"}
         .bind(HistogramServerStatusMetric::computeBounds<uint64_t>(11, 256, 4));

/**
 * Records server status metrics for a sample persisted by analyze's sample statType.
 */
void recordPersistedSampleMetrics(const ce::PersistedSampleSummary& summary) {
    analyzeDocsPersisted.incrementRelaxed(summary.docsPersisted);
    switch (summary.samplingMethod) {
        case ce::SamplingTechniqueEnum::kChunk:
            tasserted(13820900, "Chunk samples are never persisted");
        case ce::SamplingTechniqueEnum::kFullCollScan:
            analyzeByMethodFullCollScan.incrementRelaxed();
            break;
        case ce::SamplingTechniqueEnum::kRandom:
            analyzeByMethodRandom.incrementRelaxed();
            break;
        case ce::SamplingTechniqueEnum::kSeqScan:
        case ce::SamplingTechniqueEnum::kStrides:
            // Since kSeqScan and kStrides are test-only sampling techniques we do
            // not keep track/update in server metrics since count will always be 0.
            break;
    }

    analyzePagesHistogram.increment(summary.pagesPersisted);
    analyzeTotalBytesPersisted.incrementRelaxed(summary.bytesPersisted);
    analyzeBytesPersistedHistogram.increment(summary.bytesPersisted);
}

/**
 * Acquires 'nss' for reading and performs the collection validation shared by the histograms and
 * fieldStats statTypes: the collection must exist ('notFoundCode' preserves each statType's error
 * code) and must not be timeseries. Views never reach this point; the acquisition rejects them.
 */
CollectionAcquisition acquireAndValidateCollection(OperationContext* opCtx,
                                                   const NamespaceString& nss,
                                                   int notFoundCode) {
    auto acquisition = acquireCollectionMaybeLockFree(
        opCtx,
        CollectionAcquisitionRequest::fromOpCtx(opCtx, nss, AcquisitionPrerequisites::kRead));

    uassert(notFoundCode,
            str::stream() << "Couldn't find collection " << nss.toStringForErrorMsg(),
            acquisition.exists());

    // A scan of a timeseries collection sees the internal bucket documents rather than the
    // user's fields, so statistics would be measured on the wrong thing.
    const auto& coll = acquisition.getCollectionPtr();
    uassert(ErrorCodes::CommandNotSupported,
            "Analyze command is not supported on timeseries collections",
            !coll->isTimeseriesCollection() || !coll->isNewTimeseriesWithoutView());

    return acquisition;
}

bool isEligibleFieldStatsIndex(const IndexCatalogEntry& entry, const CollatorInterface* collator) {
    const auto* descriptor = entry.descriptor();
    const auto indexType = descriptor->getIndexType();
    return (indexType == INDEX_BTREE || indexType == INDEX_HASHED) && !descriptor->isPartial() &&
        !descriptor->behavesAsSparse() && !descriptor->hidden() &&
        CollatorInterface::collatorsMatch(entry.getCollator(), collator);
}

boost::optional<FieldPath> parseFieldStatsIndexPath(std::string_view path) {
    if (!FieldRef(path).getNumericPathComponents().empty()) {
        return boost::none;
    }
    if (auto parsed = fieldPathWithValidationStatus(std::string{path}); parsed.isOK()) {
        return std::move(parsed.getValue());
    }
    return boost::none;
}

/** Returns the distinct index key paths used to collect single-field statistics. */
std::vector<FieldPath> getSingleFieldIndexPaths(const CollectionPtr& coll) {
    const auto entries =
        coll->getIndexCatalog()->getEntriesShared(IndexCatalog::InclusionPolicy::kAll);
    const auto* collator = coll->getDefaultCollator();
    stdx::unordered_set<std::string_view> fieldNames;
    std::vector<FieldPath> paths;
    // The implicit clustered _id index uses the same collection collation as field stats.
    if (clustered_util::isClusteredOnId(coll->getClusteredInfo())) {
        fieldNames.emplace("_id");
        paths.emplace_back("_id");
    }
    for (const auto& entry : entries) {
        const auto* descriptor = entry->descriptor();
        if (!isEligibleFieldStatsIndex(*entry, collator)) {
            continue;
        }
        for (const auto& key : descriptor->keyPattern()) {
            const auto path = key.fieldNameStringData();
            if (const auto [_, isNewPath] = fieldNames.emplace(path); !isNewPath) {
                continue;
            }
            if (auto parsed = parseFieldStatsIndexPath(path)) {
                paths.push_back(std::move(*parsed));
            }
        }
    }
    return paths;
}

/** Returns distinct two- and three-field prefixes of the eligible compound indexes. */
std::vector<std::vector<FieldPath>> getCompoundIndexPathTuples(const CollectionPtr& coll) {
    constexpr size_t kMinPrefixLength = 2;
    constexpr size_t kMaxPrefixLength = 3;

    const auto entries =
        coll->getIndexCatalog()->getEntriesShared(IndexCatalog::InclusionPolicy::kAll);
    const auto* collator = coll->getDefaultCollator();
    std::set<std::vector<FieldPath>> tuples;
    for (const auto& entry : entries) {
        const auto* descriptor = entry->descriptor();
        if (std::cmp_less(descriptor->getNumFields(), kMinPrefixLength) ||
            !isEligibleFieldStatsIndex(*entry, collator)) {
            continue;
        }

        BSONObjIterator indexKeys(descriptor->keyPattern());
        std::vector<FieldPath> indexPrefix;
        indexPrefix.reserve(kMaxPrefixLength);
        while (indexPrefix.size() < kMaxPrefixLength && indexKeys.more()) {
            auto path = parseFieldStatsIndexPath(indexKeys.next().fieldNameStringData());
            if (!path) {
                break;
            }
            const bool overlapsPrefix =
                std::ranges::any_of(indexPrefix, [&](const FieldPath& earlier) {
                    return earlier.isPrefixOf(*path) || path->isPrefixOf(earlier);
                });
            if (overlapsPrefix) {
                break;
            }

            indexPrefix.push_back(std::move(*path));
        }

        // Copy each prefix so sorting it preserves index order for the next length.
        for (size_t length = kMinPrefixLength; length <= indexPrefix.size(); ++length) {
            std::vector<FieldPath> tuple(indexPrefix.begin(), indexPrefix.begin() + length);
            std::sort(tuple.begin(), tuple.end());
            tuples.insert(std::move(tuple));
        }
    }
    return {tuples.begin(), tuples.end()};
}

/** The output of scanCollectionForFieldStats(). */
template <class Stats>
struct FieldStatsScanResult {
    UUID collUuid;
    Stats stats;
    // The path of each of 'stats', if the builder reports them.
    std::vector<std::string> paths;
    // Uniform sample of the documents, projected to the top-level fields of the sample paths.
    std::vector<BSONObj> sample;
    size_t scannedDocs = 0;
};

/**
 * Validates the collection and scans it, feeding every document to the builder returned by
 * 'makeBuilder'. If 'sampleSize' is positive, also samples up to 'sampleSize' documents, projected
 * to the top-level fields of 'samplePaths', which 'makeBuilder' may fill in. Scope the source
 * acquisition to the scan so it is released before the caller writes statistics.
 */
auto scanCollectionForFieldStats(OperationContext* opCtx,
                                 const NamespaceString& nss,
                                 size_t sampleSize,
                                 const std::vector<FieldPath>& samplePaths,
                                 auto makeBuilder) {
    auto acquisition = acquireAndValidateCollection(opCtx, nss, 13175802);
    const auto& coll = acquisition.getCollectionPtr();
    uassert(13175804,
            str::stream() << nss.toStringForErrorMsg()
                          << " is not a normal or clustered collection",
            (nss.isNormalCollection() || coll->isClustered()) && !nss.isOplog() &&
                !coll->isTimeseriesCollection());
    // system.stats.fieldStats is shard-local and invisible through mongos.
    // TODO SERVER-133119: Support NDV statistics for sharded collections.
    uassert(13175803,
            "The fieldStats statType is not supported on sharded collections",
            !acquisition.getShardingDescription().isSharded());

    const auto collUuid = acquisition.uuid();
    // Clone so the collator stays valid across scan yields and outlives 'builder'.
    const auto collator = CollatorInterface::cloneCollator(coll->getDefaultCollator());
    auto builder = makeBuilder(coll, collator.get());

    // Keep only the top-level fields of the sample paths to bound the sample's memory.
    StringDataSet topLevelFields;
    boost::optional<ce::ReservoirSamplerL<BSONObj>> sampler;
    if (sampleSize > 0) {
        for (const auto& path : samplePaths) {
            topLevelFields.emplace(path.front());
        }
        sampler.emplace(sampleSize, SecureRandom().nextInt64());
    }

    // TODO SERVER-132681: Consider using a covered IXSCAN instead of the collection scan.
    // Full scans can exceed five minutes, so periodically release the source snapshot.
    MultipleCollectionAccessor collections(std::move(acquisition));
    auto exec = InternalPlanner::collectionScanSbe(
        opCtx, collections, PlanYieldPolicy::YieldPolicy::YIELD_AUTO);

    size_t scannedDocs = 0;
    for (BSONObj doc; exec->getNext(&doc, nullptr) == PlanExecutor::ADVANCED;
         opCtx->checkForInterrupt()) {
        builder.accumulate(doc);
        ++scannedDocs;
        if (sampler) {
            sampler->offer([&] {
                BSONObjBuilder projected;
                for (const auto& elem : doc) {
                    if (topLevelFields.contains(std::string_view{elem.fieldNameStringData()})) {
                        projected.append(elem);
                    }
                }
                return projected.obj();
            });
        }
    }

    // Read the statistics while 'collator' is still alive: the builder refers to it.
    FieldStatsScanResult<decltype(builder.getStats())> result{collUuid,
                                                              builder.getStats(),
                                                              {},
                                                              sampler ? sampler->takeSample()
                                                                      : std::vector<BSONObj>{},
                                                              scannedDocs};
    if constexpr (requires { builder.getFieldPaths(); }) {
        result.paths = builder.getFieldPaths();
    }
    return result;
}

/**
 * Builds the persisted histogram of 'path' from 'sample', or none if the sample is empty.
 */
boost::optional<ce::HistogramStatistics> buildHistogramFromSample(
    const boost::intrusive_ptr<ExpressionContext>& expCtx,
    const std::vector<BSONObj>& sample,
    size_t scannedDocs,
    const FieldPath& path,
    int numberBuckets) {
    if (sample.empty()) {
        return boost::none;
    }
    auto pathExpr = ExpressionFieldPath::createPathFromString(
        expCtx.get(), path.fullPath(), expCtx->variablesParseState);
    std::vector<stats::SBEValue> values;
    values.reserve(sample.size());
    for (const auto& doc : sample) {
        auto value = pathExpr->evaluate(Document(doc), &expCtx->variables, {});
        values.emplace_back(sbe::value::makeValue(value));
    }
    const auto histogram = stats::createCEHistogram(values, numberBuckets);
    return ce::makeHistogramStatistics(
        values.size(), static_cast<double>(sample.size()) / scannedDocs, *histogram);
}

/** The single-field statistics documents of a scan and the paths they cover. */
struct SingleFieldStatsResult {
    UUID collUuid;
    std::vector<BSONObj> documents;
    std::vector<std::string> paths;
};

/**
 * Collects one single-field statistics document per path, with a histogram of up to
 * 'numberBuckets' buckets if 'sampleSize' is positive. Empty 'paths' discovers them from the
 * collection's indexes.
 */
SingleFieldStatsResult collectSingleFieldStatsDocuments(OperationContext* opCtx,
                                                        const NamespaceString& nss,
                                                        const std::vector<FieldPath>& paths,
                                                        size_t sampleSize,
                                                        int numberBuckets) {
    // The paths the sample covers. Paths that the builder discovers during the scan on top of
    // these are not known in advance, so they get no histogram.
    std::vector<FieldPath> samplePaths;
    const auto maxMcvCountersPerField =
        QueryKnobConfiguration::get(opCtx).getMaxMcvCountersPerField();
    auto makeBuilder = [&](const CollectionPtr& coll, const CollatorInterface* collator) {
        if (paths.empty()) {
            samplePaths = getSingleFieldIndexPaths(coll);
            return ce::SingleFieldStatsBuilder(
                samplePaths,
                coll->uuid(),
                collator,
                maxMcvCountersPerField,
                QueryKnobConfiguration::get(opCtx).getAnalyzeMaxFieldPaths());
        }
        samplePaths = paths;
        return ce::SingleFieldStatsBuilder(
            paths, coll->uuid(), collator, maxMcvCountersPerField, /* maxFieldPaths */ 0);
    };
    auto scan = scanCollectionForFieldStats(opCtx, nss, sampleSize, samplePaths, makeBuilder);
    StringSet sampledTopLevelFields;
    for (const auto& path : samplePaths) {
        sampledTopLevelFields.emplace(path.front());
    }

    boost::intrusive_ptr<ExpressionContext> expCtx;
    if (!scan.sample.empty()) {
        expCtx = ExpressionContextBuilder{}.opCtx(opCtx).ns(nss).build();
    }

    SingleFieldStatsResult result{scan.collUuid, {}, {}};
    for (size_t i = 0; i < scan.stats.size(); ++i) {
        const FieldPath path(scan.paths[i]);
        if (!scan.sample.empty() && sampledTopLevelFields.contains(path.front())) {
            // A failure to build one path's histogram must not discard the NDV and MCV statistics
            // of the scan, so persist the document without a histogram instead.
            try {
                if (auto histogram = buildHistogramFromSample(
                        expCtx, scan.sample, scan.scannedDocs, path, numberBuckets)) {
                    scan.stats[i].setHistogram(std::move(*histogram));
                }
            } catch (const DBException& ex) {
                LOGV2_WARNING(13175806,
                              "Failed to build histogram for fieldStats, persisting statistics "
                              "without it",
                              logAttrs(nss),
                              "path"_attr = scan.paths[i],
                              "error"_attr = ex.toStatus());
            }
        }
        result.documents.push_back(scan.stats[i].toBSON());
        result.paths.push_back(scan.paths[i]);
    }
    return result;
}

/** Collects one compound statistics document per path tuple in a single scan. */
std::pair<UUID, std::vector<BSONObj>> collectCompoundFieldStatsDocuments(
    OperationContext* opCtx,
    const NamespaceString& nss,
    std::vector<std::vector<FieldPath>> pathTuples) {
    auto makeBuilder = [&](const CollectionPtr& coll, const CollatorInterface* collator) {
        if (pathTuples.empty()) {
            pathTuples = getCompoundIndexPathTuples(coll);
        }
        return ce::CompoundFieldStatsBatchBuilder(std::move(pathTuples), coll->uuid(), collator);
    };
    const auto scan = scanCollectionForFieldStats(opCtx, nss, /*sampleSize=*/0, {}, makeBuilder);
    std::vector<BSONObj> documents;
    documents.reserve(scan.stats.size());
    for (const auto& document : scan.stats) {
        documents.push_back(document.toBSON());
    }
    return {scan.collUuid, std::move(documents)};
}

/** Rejects the command unless persistent statistics are enabled. */
void uassertPersistentStatsEnabled(OperationContext* opCtx,
                                   const QueryKnobConfiguration& knobs,
                                   std::string_view statTypeName) {
    uassert(ErrorCodes::CommandNotSupported,
            str::stream() << "The analyze command with the " << statTypeName
                          << " statType requires featureFlagPersistentStats to be enabled",
            feature_flags::gFeatureFlagPersistentStats.isEnabled(
                VersionContext::getDecoration(opCtx),
                serverGlobalParams.featureCompatibility.acquireFCVSnapshot()));
    uassert(ErrorCodes::CommandNotSupported,
            "The analyze command cannot persist statistics while "
            "internalQueryDisablePersistentStats is enabled",
            !knobs.getDisablePersistentStats());
}

/** Rejects the command unless persistent field statistics are enabled. */
void uassertFieldStatsEnabled(OperationContext* opCtx, std::string_view statTypeName) {
    const auto& knobs = QueryKnobConfiguration::get(opCtx);
    uassertPersistentStatsEnabled(opCtx, knobs, statTypeName);
    // The knob gates the whole persistent-NDV feature: while it is off, statistics are neither
    // collected nor consumed.
    uassert(ErrorCodes::CommandNotSupported,
            str::stream() << "The analyze command with the " << statTypeName
                          << " statType requires internalQueryEnablePersistentNDVStats to be "
                             "enabled",
            knobs.getEnablePersistentNDVStats());
}

/** Validates and parses each of 'paths'. */
std::vector<FieldPath> parseKeyPaths(const std::vector<std::string>& paths) {
    std::vector<FieldPath> parsed;
    parsed.reserve(paths.size());
    for (const auto& path : paths) {
        ce::validateFieldStatsPath(path);
        parsed.emplace_back(path);
    }
    return parsed;
}

std::vector<FieldPath> getFieldStatsKeyPaths(const AnalyzeCommandRequest& cmd) {
    if (const auto& key = cmd.getKey()) {
        return std::visit(
            OverloadedVisitor{[](const std::string& single) { return parseKeyPaths({single}); },
                              [](const std::vector<std::string>& multiple) {
                                  return parseKeyPaths(multiple);
                              }},
            *key);
    }
    return {};
}

/**
 * Upserts the statistics documents, replacing earlier ones with the same _id, after verifying that
 * the source collection was not dropped or recreated since the scan.
 */
void persistFieldStatsDocuments(OperationContext* opCtx,
                                const NamespaceString& nss,
                                const UUID& collUuid,
                                const std::vector<BSONObj>& documents,
                                const std::vector<std::string>& histogramPaths = {}) {
    // With no key paths, statistics can be empty if fieldStats has no eligible index paths and
    // discovers no fields (e.g. with a zero budget), or compoundNdv has no eligible index prefixes.
    // An update command requires at least one update.
    if (documents.empty()) {
        return;
    }
    const auto statsNss = NamespaceStringUtil::deserialize(
        nss.dbName(), NamespaceString::kStatsFieldStatsCollectionName);

    write_ops::UpdateCommandRequest request(statsNss);
    size_t commandSize = write_ops::getUpdateHeaderSizeEstimate(request);
    std::vector<write_ops::UpdateOpEntry> entries;
    for (const auto& document : documents) {
        write_ops::UpdateOpEntry entry;
        entry.setQ(BSON("_id" << document["_id"]));
        entry.setU(write_ops::UpdateModification::parseFromClassicUpdate(document));
        entry.setUpsert(true);
        commandSize +=
            entry.toBSON().objsize() + write_ops::kWriteCommandBSONArrayPerElementOverheadBytes;
        entries.push_back(std::move(entry));
    }
    // MCVs are optional; omit them from the whole batch if it exceeds the BSON size limit.
    if (commandSize > BSONObjMaxUserSize) {
        for (size_t i = 0; i < documents.size(); ++i) {
            entries[i].setU(write_ops::UpdateModification::parseFromClassicUpdate(
                documents[i].removeField(ce::SingleFieldStatsDoc::kMcvSketchFieldName)));
        }
    }
    request.setUpdates(std::move(entries));
    request.setOrdered(false);  // keep going if one entry fails; all errors are reported

    hangBeforePersistingFieldStats.pauseWhileSet(opCtx);

    // Reacquire with the scanned UUID to reject a dropped or recreated source collection.
    acquireCollectionMaybeLockFree(opCtx,
                                   CollectionAcquisitionRequest::fromOpCtx(
                                       opCtx, nss, AcquisitionPrerequisites::kRead, collUuid));

    const bool wasInternalClient = isInternalClient(opCtx->getClient());
    if (!wasInternalClient) {
        opCtx->getClient()->setIsInternalClient(true);
    }
    ScopeGuard resetInternalClient([&] {
        if (!wasInternalClient) {
            opCtx->getClient()->setIsInternalClient(false);
        }
    });

    DBDirectClient client(opCtx);
    BSONObj reply;
    client.runCommand(statsNss.dbName(), request.toBSON(), reply);
    // Some documents may have been replaced even if the command reports an error.
    auto& statsCatalog = stats::StatsCatalog::get(opCtx);
    statsCatalog.invalidateFieldStats(collUuid);
    // The documents share the persisted statistics with the histogram cache, which is keyed by
    // path, so a stale histogram must not outlive the write.
    for (const auto& path : histogramPaths) {
        uassertStatusOK(statsCatalog.invalidatePath(nss, path));
    }
    uassertStatusOK(getStatusFromWriteCommandReply(reply));
}

void runFieldStats(OperationContext* opCtx, const AnalyzeCommandRequest& cmd) {
    uassertFieldStatsEnabled(opCtx, "fieldStats");
    uassert(ErrorCodes::InvalidOptions,
            "sampleRate is not supported with the fieldStats statType, use sampleSize",
            !cmd.getSampleRate());
    // Enable histograms building only in the test mode.
    const bool buildHistograms = getTestCommandsEnabled();
    uassert(ErrorCodes::CommandNotSupported,
            "sampleSize and numberBuckets require test commands to be enabled",
            buildHistograms || (!cmd.getSampleSize() && !cmd.getNumberBuckets()));
    constexpr int kDefaultHistogramSampleSize = 30000;
    // The sample is held in memory, so bound its size.
    constexpr int kMaxFieldStatsSampleSize = 500000;
    const int sampleSize =
        buildHistograms ? cmd.getSampleSize().value_or(kDefaultHistogramSampleSize) : 0;
    uassert(ErrorCodes::BadValue,
            str::stream() << "sampleSize must not exceed " << kMaxFieldStatsSampleSize
                          << " with the fieldStats statType",
            sampleSize <= kMaxFieldStatsSampleSize);
    const auto [collUuid, documents, paths] = collectSingleFieldStatsDocuments(
        opCtx,
        cmd.getNamespace(),
        getFieldStatsKeyPaths(cmd),
        sampleSize,
        cmd.getNumberBuckets().value_or(stats::ScalarHistogram::kMaxBuckets));
    persistFieldStatsDocuments(opCtx, cmd.getNamespace(), collUuid, documents, paths);
}

void runCompoundNdv(OperationContext* opCtx, const AnalyzeCommandRequest& cmd) {
    uassertFieldStatsEnabled(opCtx, "compoundNdv");
    std::vector<std::vector<FieldPath>> pathTuples;
    if (auto paths = getFieldStatsKeyPaths(cmd); !paths.empty()) {
        pathTuples.push_back(std::move(paths));
    }
    const auto [collUuid, documents] =
        collectCompoundFieldStatsDocuments(opCtx, cmd.getNamespace(), std::move(pathTuples));
    persistFieldStatsDocuments(opCtx, cmd.getNamespace(), collUuid, documents);
}

std::pair<UUID, boost::optional<PersistentStatsConfig>> readPersistentStatsConfig(
    OperationContext* opCtx, const NamespaceString& nss) {
    auto acquisition = acquireCollectionMaybeLockFree(
        opCtx,
        CollectionAcquisitionRequest::fromOpCtx(opCtx, nss, AcquisitionPrerequisites::kRead));

    uassert(13786900,
            str::stream() << "Couldn't find collection " << nss.toStringForErrorMsg(),
            acquisition.exists());

    const auto& coll = acquisition.getCollectionPtr();
    return std::pair{acquisition.uuid(), coll->getPersistentStatsConfig()};
}

void runSample(OperationContext* opCtx, const NamespaceString& nss) {
    auto* tickSource = opCtx->getServiceContext()->getTickSource();
    auto startTicks = tickSource->getTicks();

    const auto& qkc = QueryKnobConfiguration::get(opCtx);
    uassertPersistentStatsEnabled(opCtx, qkc, "sample");

    const auto [collUuid, persistentStatsConfig] = readPersistentStatsConfig(opCtx, nss);

    const size_t requestedSampleSize =
        ce::calculatePersistentSampleSize(persistentStatsConfig, qkc);

    hangBeforeGeneratingSample.pauseWhileSet(opCtx);

    const ce::SampleSpec spec =
        ce::makePersistentSampleRequestSpec(nss, collUuid, requestedSampleSize);

    // TODO SERVER-140996: Investigate if this is the right yield policy to ensure we sample
    // from a consistent snapshot.
    ce::SampleManager sampleManager(PlanYieldPolicy::YieldPolicy::INTERRUPT_ONLY,
                                    nullptr /*customerQueryExpCtx*/,
                                    PSAMEQueue::get(opCtx->getServiceContext()));
    const auto summary = uassertStatusOK(sampleManager.refresh(opCtx, spec));
    recordPersistedSampleMetrics(summary);

    auto durationMicros = tickSource->ticksTo<Microseconds>(tickSource->getTicks() - startTicks);
    analyzeMicros.increment(durationMicros);
    analyzeMicrosHistogram.increment(durationCount<Microseconds>(durationMicros));
}

/**
 * Validates the collection and scans it under one acquisition, returning the UUID, a clone of the
 * default collator, and the sampled values of 'key'. Sets 'sampleRate' to the proportion
 * actually requested.
 */
std::tuple<UUID, std::unique_ptr<CollatorInterface>, std::vector<stats::SBEValue>>
collectHistogramValues(OperationContext* opCtx,
                       const NamespaceString& nss,
                       std::string_view key,
                       boost::optional<double>& sampleRate,
                       boost::optional<int> sampleSize) {
    std::vector<stats::SBEValue> values;
    auto acquisition = acquireAndValidateCollection(opCtx, nss, 6799700);
    const UUID collUuid = acquisition.uuid();
    AutoStatsTracker statsTracker(opCtx,
                                  nss,
                                  Top::LockType::ReadLocked,
                                  AutoStatsTracker::LogMode::kUpdateTopAndCurOp,
                                  DatabaseProfileSettings::get(opCtx->getServiceContext())
                                      .getDatabaseProfileLevel(nss.dbName()));
    const auto& coll = acquisition.getCollectionPtr();

    // Namespace cannot be capped collection
    uassert(6799701,
            str::stream() << "Analyze command is not supported on capped collections",
            !coll->isCapped());

    // Namespace is normal or clustered collection
    uassert(6799702,
            str::stream() << nss.toStringForErrorMsg()
                          << " is not a normal or clustered collection",
            nss.isNormalCollection() || coll->isClustered());

    ce::validateFieldStatsPath(key);
    const auto numRecords = static_cast<size_t>(coll->numRecords(opCtx));
    size_t draws = numRecords;
    if (sampleSize) {
        draws = std::min(static_cast<size_t>(*sampleSize), numRecords);
        sampleRate = numRecords == 0 ? 1.0 : static_cast<double>(draws) / numRecords;
    } else if (sampleRate) {
        draws = std::min(numRecords, static_cast<size_t>(std::ceil(*sampleRate * numRecords)));
    }
    auto expCtx = ExpressionContextBuilder{}.opCtx(opCtx).ns(nss).build();
    auto path = ExpressionFieldPath::createPathFromString(
        expCtx.get(), std::string{key}, expCtx->variablesParseState);
    auto collator = CollatorInterface::cloneCollator(coll->getDefaultCollator());
    if (draws == 0) {
        return {collUuid, std::move(collator), std::move(values)};
    }
    ce::SampleSpec spec{
        .nss = nss,
        .requestedSampleSize = draws,
        .topLevelSampleFieldNames = {std::string{FieldRef(key).getPart(0)}},
    };
    // The scan does not filter orphans, so drop them here. The shard key must survive the
    // projection for that. Orphans still count toward 'draws', so a sampled run can come up short.
    boost::optional<ShardFiltererImpl> shardFilterer;
    if (acquisition.getShardingDescription().isSharded()) {
        shardFilterer.emplace(*acquisition.getShardingFilter());
        for (const auto& field : acquisition.getShardingDescription().getKeyPatternFields()) {
            spec.topLevelSampleFieldNames.emplace(field->getPart(0));
        }
    }
    MultipleCollectionAccessor collections(std::move(acquisition));
    // Histogram sampling must not inherit the test-only overrides for sampling CE.
    ce::OnTheFlySampleLoader loader(opCtx,
                                    collections,
                                    PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                    expCtx,
                                    draws == numRecords ? ce::SamplingTechniqueEnum::kFullCollScan
                                                        : ce::SamplingTechniqueEnum::kRandom);
    const auto sample = uassertStatusOK(loader.tryLoad(spec));
    for (const auto& doc : sample.docs()) {
        if (shardFilterer &&
            shardFilterer->documentBelongsToMe(doc) !=
                ShardFilterer::DocumentBelongsResult::kBelongs) {
            continue;
        }
        auto value = path->evaluate(Document(doc), &expCtx->variables, {});
        values.emplace_back(sbe::value::makeValue(value));
    }
    return {collUuid, std::move(collator), std::move(values)};
}

void runHistograms(OperationContext* opCtx,
                   const NamespaceString& nss,
                   boost::optional<std::string_view> key,
                   boost::optional<double> sampleRate,
                   boost::optional<int> sampleSize,
                   boost::optional<int> numberBuckets) {
    uassert(ErrorCodes::CommandNotSupported, "no such command: analyze", getTestCommandsEnabled());

    uassert(9820001, "The histograms statType requires a key to be specified", key);

    // Sample rate and sample size can't both be present
    uassert(6799705,
            "Only one of sampleRate and sampleSize may be present",
            !sampleRate || !sampleSize);

    auto [collUuid, collator, values] =
        collectHistogramValues(opCtx, nss, *key, sampleRate, sampleSize);

    // We need to perform this operation with internal permissions.
    const bool wasInternalClient = isInternalClient(opCtx->getClient());
    if (!wasInternalClient) {
        opCtx->getClient()->setIsInternalClient(true);
    }

    ScopeGuard resetInternalClient([&] {
        if (!wasInternalClient) {
            opCtx->getClient()->setIsInternalClient(false);
        }
    });

    if (!values.empty()) {
        auto histogram = stats::createCEHistogram(
            values, numberBuckets.value_or(stats::ScalarHistogram::kMaxBuckets));
        const auto histogramStats =
            ce::makeHistogramStatistics(values.size(), sampleRate.value_or(1.0), *histogram);

        // The histogram lives in the single-field statistics document of the path. Only touch the
        // histogram of an existing document, so that the sketches of a fieldStats run survive.
        const auto statsNss = NamespaceStringUtil::deserialize(
            nss.dbName(), NamespaceString::kStatsFieldStatsCollectionName);
        const auto docId = ce::makeFieldStatsId(collUuid, {std::string{*key}}, collator.get());
        const auto& collation = collator ? collator->getSpec() : CollationSpec::kSimpleCollation;
        const auto histogramObj = histogramStats.toBSON();
        const auto update =
            BSON("$set" << BSON("histogram" << histogramObj) << "$setOnInsert"
                        << BSON("schemaVersion" << ce::kFieldStatsSchemaVersion << "collectedAt"
                                                << opCtx->fastClockSource().now() << "collation"
                                                << collation.toBSON() << "basicStatistics"
                                                << histogramObj["basicStatistics"]));
        DBDirectClient client(opCtx);
        uassertStatusOK(getStatusFromWriteCommandReply(
            client.updateAcknowledged(statsNss, BSON("_id" << docId), update, /*upsert=*/true)));
        stats::StatsCatalog::get(opCtx).invalidateFieldStats(collUuid);
    }

    // Invalidate statistics in the cache for the analyzed path
    stats::StatsCatalog& statsCatalog = stats::StatsCatalog::get(opCtx);
    uassertStatusOK(statsCatalog.invalidatePath(nss, std::string{*key}));
}

class CmdAnalyze final : public TypedCommand<CmdAnalyze> {
public:
    using Request = AnalyzeCommandRequest;

    AllowedOnSecondary secondaryAllowed(ServiceContext*) const override {
        return AllowedOnSecondary::kNever;
    }

    std::string help() const override {
        return "Command to generate statistics for a collection for use in the optimizer.";
    }

    ReadWriteType getReadWriteType() const override {
        return ReadWriteType::kWrite;
    }

    class Invocation final : public InvocationBase {
    public:
        using InvocationBase::InvocationBase;

        bool supportsWriteConcern() const final {
            return true;
        }

        NamespaceString ns() const final {
            return request().getNamespace();
        }

        void typedRun(OperationContext* opCtx) {
            const auto& cmd = request();
            const NamespaceString& nss = ns();

            // TODO SERVER-133120: Model the analyze command as an abstract class with one
            // implementation per statType instead of dispatching here.
            const auto statType = cmd.getStatType();
            const auto& key = cmd.getKey();
            // Only the field statistics statTypes give the array form of 'key' a meaning.
            uassert(13176200,
                    "an array of key paths is only supported with statType: \"fieldStats\" or "
                    "\"compoundNdv\"",
                    !key || std::holds_alternative<std::string>(*key) ||
                        statType == AnalyzeStatTypeEnum::kFieldStats ||
                        statType == AnalyzeStatTypeEnum::kCompoundNdv);

            switch (statType) {
                case AnalyzeStatTypeEnum::kSample:
                    uassert(ErrorCodes::InvalidOptions,
                            "sampleSize is not supported with the sample statType",
                            !cmd.getSampleSize());
                    runSample(opCtx, nss);
                    break;
                case AnalyzeStatTypeEnum::kFieldStats:
                    runFieldStats(opCtx, cmd);
                    break;
                case AnalyzeStatTypeEnum::kCompoundNdv:
                    runCompoundNdv(opCtx, cmd);
                    break;
                case AnalyzeStatTypeEnum::kHistograms:
                    runHistograms(
                        opCtx,
                        nss,
                        key ? boost::optional<std::string_view>(std::get<std::string>(*key))
                            : boost::none,
                        cmd.getSampleRate(),
                        cmd.getSampleSize(),
                        cmd.getNumberBuckets());
                    break;
            }
        }

    private:
        void doCheckAuthorization(OperationContext* opCtx) const override {
            auto* authzSession = AuthorizationSession::get(opCtx->getClient());
            const NamespaceString& ns = request().getNamespace();

            uassert(ErrorCodes::Unauthorized,
                    str::stream() << "Not authorized to call analyze on collection "
                                  << ns.toStringForErrorMsg(),
                    authzSession->isAuthorizedForActionsOnNamespace(ns, ActionType::analyze));

            // Require find privilege to prevent analyze from being used as a proxy to read
            // documents from collections the caller cannot directly access.
            uassert(ErrorCodes::Unauthorized,
                    str::stream() << "Not authorized to read collection "
                                  << ns.toStringForErrorMsg(),
                    authzSession->isAuthorizedForActionsOnNamespace(ns, ActionType::find));
        }
    };
};
MONGO_REGISTER_COMMAND(CmdAnalyze).forShard();

}  // namespace
}  // namespace mongo
