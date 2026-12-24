// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/ce/sampling/sample_manager.h"

#include "mongo/base/error_codes.h"
#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/client.h"
#include "mongo/db/collection_crud/collection_write_path.h"
#include "mongo/db/commands/feature_compatibility_version.h"
#include "mongo/db/commands/server_status/histogram_server_status_metric.h"
#include "mongo/db/commands/server_status/server_status_metric.h"
#include "mongo/db/exec/collection_scan_common.h"
#include "mongo/db/feature_flag.h"
#include "mongo/db/namespace_string_util.h"
#include "mongo/db/query/compiler/ce/persistence/persistent_stats_manager.h"
#include "mongo/db/query/compiler/ce/persistence/psame_queue.h"
#include "mongo/db/query/compiler/ce/sampling/fetch_and_persist_sample_task.h"
#include "mongo/db/query/compiler/ce/sampling/on_the_fly_sample_loader.h"
#include "mongo/db/query/compiler/ce/sampling/persistent_sample_gen.h"
#include "mongo/db/query/compiler/ce/sampling/persistent_sample_loader.h"
#include "mongo/db/query/compiler/ce/sampling/sample_memory_util.h"
#include "mongo/db/query/internal_plans.h"
#include "mongo/db/query/query_feature_flags_gen.h"
#include "mongo/db/query/query_knobs/query_knob_configuration.h"
#include "mongo/db/query/query_optimization_knobs_gen.h"
#include "mongo/db/query/query_settings/query_settings_gen.h"
#include "mongo/db/query/record_id_bound.h"
#include "mongo/db/record_id_helpers.h"
#include "mongo/db/repl/storage_interface.h"
#include "mongo/db/server_options.h"
#include "mongo/db/shard_role/lock_manager/exception_util.h"
#include "mongo/db/shard_role/shard_catalog/clustered_collection_util.h"
#include "mongo/db/shard_role/shard_catalog/collection_options.h"
#include "mongo/db/shard_role/shard_role.h"
#include "mongo/db/shard_role/transaction_resources.h"
#include "mongo/db/storage/record_store.h"
#include "mongo/db/storage/snapshot.h"
#include "mongo/db/storage/write_unit_of_work.h"
#include "mongo/db/version_context.h"
#include "mongo/idl/idl_parser.h"
#include "mongo/logv2/log.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/str.h"
#include "mongo/util/time_support.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQueryCE

namespace mongo::ce {

MONGO_FAIL_POINT_DEFINE(hangBeforePersistingSample);

namespace {

MONGO_FAIL_POINT_DEFINE(hangAfterFindingMaxPersistentSampleGenId);
MONGO_FAIL_POINT_DEFINE(hangBeforeDeletingPreviousPersistentSampleGenerations);
MONGO_FAIL_POINT_DEFINE(hangAfterFindingPersistentSamplePageToDelete);
MONGO_FAIL_POINT_DEFINE(hangAfterInsertingPersistentSamplePage);

// Write conflicts hit by each persisted sample while writing its generation. Bounds are 1 to 16
// conflicts.
auto& persistSampleWriteConflictsHistogram =
    *MetricBuilder<HistogramServerStatusMetric>{"query.analyze.sample.histograms.writeConflicts"}
         .bind(HistogramServerStatusMetric::computeBounds<uint64_t>(5, 1, 2));

// Write conflicts hit by each persisted sample while deleting the previous generations. Bounds are
// 1 to 16 conflicts.
auto& persistSampleDeleteWriteConflictsHistogram =
    *MetricBuilder<HistogramServerStatusMetric>{
        "query.analyze.sample.histograms.deleteWriteConflicts"}
         .bind(HistogramServerStatusMetric::computeBounds<uint64_t>(5, 1, 2));

/**
 * Maximum overhead a single object element could add to an open BSON array:
 *  - 1 byte for the element type
 *  - 1 byte for the field name's NUL terminator
 *  - 1 byte per digit of the max possible array index.
 */
const int kArrayElementMaxOverheadBytes =
    2 + static_cast<int>(std::to_string(BSONObjMaxUserSize / BSONObj::kMinBSONLength).length());

/**
 * Trailing bytes required close a page's open `docs` array and its enclosing object.
 * 1 EOO byte per open scope.
 */
constexpr int kBytesToClosePage = 2;

/**
 * Number of bytes taken up by the `numDocsDiscarded` field in the PersistentSampleDoc type.
 */
constexpr int kNumDocsDiscardedFieldBytes = 1 /* type indicator */ +
    (sizeof("numDocsDiscarded")) /* field name (including null-terminator) */
    + 8 /* long type */;

constexpr int kNumPagesFieldBytes = 1 /* type indicator */ +
    (sizeof("numPages")) /* field name (including null-terminator) */
    + 4 /* int type */;

/**
 * Appends every field of a sample page document except the `docs` array, leaving `builder` ready
 * for the caller to append that array.
 */
void appendSamplePageMetadata(BSONObjBuilder& builder,
                              const UUID& collectionUuid,
                              SamplingTechniqueEnum method,
                              SamplingTechniqueEnum actualMethod,
                              size_t requestedSampleSize,
                              uint64_t genId,
                              int pageNo,
                              Date_t createdAt) {
    const std::string id = makePersistentSampleId(collectionUuid, pageNo, genId);

    builder.append(PersistentSampleDoc::k_idFieldName, id);
    builder.append(PersistentSampleDoc::kPageNoFieldName, pageNo);
    builder.append(PersistentSampleDoc::kCollectionUuidFieldName, collectionUuid.toString());
    builder.append(PersistentSampleDoc::kSchemaVersionFieldName, kPersistentSampleSchemaVersion);
    builder.appendDate(PersistentSampleDoc::kCreatedAtFieldName, createdAt);
    builder.append(PersistentSampleDoc::kRequestedSampleSizeFieldName,
                   static_cast<long long>(requestedSampleSize));
    builder.append(PersistentSampleDoc::kSamplingMethodFieldName, idlSerialize(actualMethod));
    builder.append(PersistentSampleDoc::kRequestedSamplingMethodFieldName, idlSerialize(method));
}

/**
 * Results of running `findPersistentSampleGenIds`.
 *
 * This contains the found document IDs and the next available gen_id to insert.
 */
struct FindPersistentSampleGenIdsResult {
    std::vector<RecordId> found = {};
    uint64_t nextGenId = 0;
};

/**
 * Checks if there are any persistent sample pages for the given collection.
 *
 * Does it by seeking the record store for the minimum ID of the given collection's sample pages.
 */
StatusWith<bool> hasPersistentSamplePages(OperationContext* opCtx,
                                          const DatabaseName& dbName,
                                          const UUID& collectionUuid) {
    const auto samplesNss = NamespaceStringUtil::deserialize(dbName, kSamplesCollectionName);
    const auto [minId, maxId] = makePersistentSampleAllGenerationsIdRange(collectionUuid);

    const auto collection = acquireCollectionMaybeLockFree(
        opCtx,
        CollectionAcquisitionRequest(samplesNss,
                                     PlacementConcern::kPretendUnsharded,
                                     repl::ReadConcernArgs::get(opCtx),
                                     AcquisitionPrerequisites::kRead));
    if (!collection.exists()) {
        return false;
    }

    if (!collection.getCollectionPtr()->isClustered()) {
        return Status(ErrorCodes::UnsupportedFormat, "samples collection is not clustered on _id");
    }

    const auto recordIdForId = [](std::string_view id) {
        return record_id_helpers::keyForObj(BSON(PersistentSampleDoc::k_idFieldName << id));
    };

    auto cursor = collection.getCollectionPtr()->getRecordStore()->getCursor(
        opCtx, *shard_role_details::getRecoveryUnit(opCtx), /*forward=*/true);
    const auto record =
        cursor->seek(recordIdForId(minId), SeekableRecordCursor::BoundInclusion::kInclude);
    return record && record->id < recordIdForId(maxId);
}

/**
 * Find all currently available persistent sample IDs with generation information
 *
 * Note that this fails if the next available genId overflows
 */
FindPersistentSampleGenIdsResult findPersistentSampleGenIds(OperationContext* opCtx,
                                                            const CollectionAcquisition& collection,
                                                            const UUID& collectionUuid) {
    const auto [minId, maxId] = makePersistentSampleAllGenerationsIdRange(collectionUuid);
    const auto recordIdForId = [&opCtx](std::string_view id) {
        return RecordIdBound(
            record_id_helpers::keyForObj(BSON(PersistentSampleDoc::k_idFieldName << id)));
    };

    // TODO SERVER-138844. Compare this approach to a query that sorts and limits 1.
    auto exec = InternalPlanner::collectionScan(
        opCtx,
        collection,
        PlanYieldPolicy::YieldPolicy::INTERRUPT_ONLY,
        InternalPlanner::FORWARD,
        /*resumeAfterRecordId=*/boost::none,
        recordIdForId(minId),
        recordIdForId(maxId),
        CollectionScanParams::ScanBoundInclusion::kIncludeStartRecordOnly);

    // page here is a view into WT's own buffer so adding a projection to only fetch the _id field
    // would not be more efficient.
    uint64_t maxGenId = 0;
    std::vector<RecordId> found;
    BSONObj page;
    RecordId recordId;
    while (exec->getNext(&page, &recordId) == PlanExecutor::ADVANCED) {
        found.emplace_back(recordId);

        const BSONElement idElem = page[PersistentSampleDoc::k_idFieldName];
        if (idElem.type() != BSONType::string) {
            // Logging it to get it monitored but intentionally not affecting the server
            // since this record is now in found and will be deleted in next execution.
            tassertedNoThrow(13542700,
                             str::stream() << "persistent sample _id of collection "
                                           << collectionUuid << " is not a string: " << idElem);
            continue;
        }
        const auto genId = parsePersistentSampleGenId(idElem.valueStringData(), collectionUuid);
        if (!genId.isOK()) {
            // Logging it to get it monitored but intentionally not affecting the server
            // since this record is now in found and will be deleted in next execution.
            tassertedNoThrow(13542701, genId.getStatus().reason());
            continue;
        }

        maxGenId = std::max(maxGenId, genId.getValue());
    }

    // Now that we've found the current max value (0 if no previous entries were
    // found), we return the next logical one.
    //
    // Note that while it is unlikely that a generation ever reach the max value,
    // we still assert here.
    //
    // TODO SERVER-138846 let it wrap to zero and handle it gracefully.
    tassert(13541600,
            str::stream() << "Persistent sample gen_id of collection " << collectionUuid
                          << " cannot be incremented past " << maxGenId,
            maxGenId < std::numeric_limits<uint64_t>::max());

    return FindPersistentSampleGenIdsResult{
        .found = std::move(found),
        .nextGenId = maxGenId + 1,
    };
}

/**
 * Returns whether a sample of 'collection', which 'nss' names, can be persisted.
 */
Status checkSampleCanBePersisted(const CollectionPtr& collection, const NamespaceString& nss) {
    if (collection->isTimeseriesCollection() && collection->isNewTimeseriesWithoutView()) {
        return Status(ErrorCodes::IllegalOperation,
                      "Persistent samples aren't supported on timeseries collections");
    }
    if (!nss.isReplicated()) {
        return Status(ErrorCodes::IllegalOperation,
                      "Persistent samples aren't supported on unreplicated collections");
    }
    return Status::OK();
}

/**
 * Asks PSAME, through 'psameQueue', to persist a sample of the collection 'loadSpec' describes, so
 * that later loads find it.
 */
void scheduleSamplePersistence(OperationContext* opCtx,
                               const MultipleCollectionAccessor& collections,
                               const SampleSpec& loadSpec,
                               PSAMEQueue& psameQueue) {
    // Only PSAME persists the requested samples.
    if (!isPSAMEEnabled(opCtx)) {
        return;
    }

    const CollectionPtr& collection = collections.lookupCollection(loadSpec.nss);
    if (!collection || !checkSampleCanBePersisted(collection, loadSpec.nss).isOK()) {
        return;
    }

    const size_t requestedSampleSize =
        calculatePersistentSampleSize(collection->getPersistentStatsConfig(),
                                      QueryKnobConfiguration(query_settings::QuerySettings{}));
    SampleSpec persistSpec =
        makePersistentSampleRequestSpec(loadSpec.nss, collection->uuid(), requestedSampleSize);
    if (!psameQueue.tryPush(std::make_unique<FetchAndPersistSampleTask>(std::move(persistSpec)))) {
        // TODO SERVER-135432: Count the dropped requests.
        LOGV2_DEBUG(13542104,
                    5,
                    "Dropping the request to persist a sample: the PSAME queue is full or closed",
                    logAttrs(loadSpec.nss),
                    "collectionUuid"_attr = collection->uuid());
    }
}

}  // namespace

std::vector<BSONObj> makePersistentSamplePageDocs(const UUID& collectionUuid,
                                                  SamplingTechniqueEnum method,
                                                  SamplingTechniqueEnum actualMethod,
                                                  size_t requestedSampleSize,
                                                  uint64_t genId,
                                                  const std::vector<BSONObj>& sample,
                                                  Date_t createdAt) {
    // The `numDocsDiscarded` field needs to be the same across all pages and we can't determine it
    // until after we've looped through the entire sample. So we store all the builders in a vector
    // so that we can keep them open until we're ready to append `numDocsDiscarded` to the page.
    // Then we can close them.
    std::vector<BSONObjBuilder> builders;
    size_t docIdx = 0;
    int pageNo = 0;
    size_t numDiscarded = 0;

    const double maxDiscardFraction = internalQueryMaxPersistentSampleDiscardFraction.load();
    do {
        builders.emplace_back();
        auto& builder = builders.back();
        appendSamplePageMetadata(builder,
                                 collectionUuid,
                                 method,
                                 actualMethod,
                                 requestedSampleSize,
                                 genId,
                                 pageNo,
                                 createdAt);
        BSONArrayBuilder docsArr(builder.subarrayStart(PersistentSampleDoc::kDocsFieldName));

        // Size of this page with its metadata but no documents.
        const int emptyPageLenBytes = builder.len();

        int docsOnPage = 0;
        while (docIdx < sample.size()) {
            const BSONObj& doc = sample[docIdx];

            // Calculate the maximum number of bytes this document would add to a page.
            const int docSizeWithOverheadBytes = doc.objsize() + kArrayElementMaxOverheadBytes +
                kBytesToClosePage + kNumDocsDiscardedFieldBytes + kNumPagesFieldBytes;

            // Calculate the maximum size the page could be after adding this document.
            const int projectedPageSize = builder.len() + docSizeWithOverheadBytes;

            if (emptyPageLenBytes + docSizeWithOverheadBytes > BSONObjMaxUserSize) {
                // A document that cannot fit on an otherwise empty page can never be persisted.
                // Discard it and continue filling the current page, unless too much of the full
                // sample has been discarded already.
                ++numDiscarded;
                ++docIdx;
                LOGV2_WARNING(13106001,
                              "Discarding sampled document that exceeds the maximum persistable "
                              "size",
                              "collectionUuid"_attr = collectionUuid,
                              "docSizeBytes"_attr = doc.objsize(),
                              "numDiscarded"_attr = numDiscarded,
                              "sampleSize"_attr = sample.size());
                uassert(13106000,
                        str::stream() << "Sampled documents discarded due to exceeding the maximum "
                                         "persistable size ("
                                      << numDiscarded << " of " << sample.size()
                                      << ") exceed the maximum discardable fraction of the sample ("
                                      << maxDiscardFraction * 100 << "%)",
                        static_cast<double>(numDiscarded) <=
                            maxDiscardFraction * static_cast<double>(sample.size()));
                continue;
            } else if (projectedPageSize > BSONObjMaxUserSize) {
                // This doc doesn't fit on the current page but might fit on a fresh one. Leave
                // it for the next page.
                break;
            }
            docsArr.append(doc);
            ++docsOnPage;
            ++docIdx;
        }


        docsArr.done();

        // Every doc left for this page turned out to be too large to persist, so the page would be
        // empty. Don't persist an empty page unless it is the only page of an empty sample.
        if (docsOnPage == 0 && pageNo > 0) {
            builders.pop_back();
            break;
        }

        ++pageNo;
    } while (docIdx < sample.size());

    std::vector<BSONObj> pages;
    pages.reserve(builders.size());
    for (auto& builder : builders) {
        builder.append(PersistentSampleDoc::kNumDocsDiscardedFieldName,
                       static_cast<long long>(numDiscarded));
        builder.append(PersistentSampleDoc::kNumPagesFieldName, static_cast<int>(builders.size()));
        BSONObj page = builder.obj();
        tassert(13044800,
                str::stream() << "Assembled sample page of " << page.objsize()
                              << " bytes exceeds the maximum BSON size of " << BSONObjMaxUserSize
                              << " bytes",
                page.objsize() <= BSONObjMaxUserSize);
        pages.push_back(std::move(page));
    }
    return pages;
}

SampleManager::SampleManager(PlanYieldPolicy::YieldPolicy yieldPolicy,
                             boost::intrusive_ptr<const ExpressionContext> customerQueryExpCtx,
                             PSAMEQueue& psameQueue)
    : _yieldPolicy(yieldPolicy),
      _customerQueryExpCtx(std::move(customerQueryExpCtx)),
      _psameQueue(psameQueue) {}

Sample SampleManager::load(OperationContext* opCtx,
                           const MultipleCollectionAccessor& collections,
                           const SampleSpec& spec) {
    auto sample = tryLoad(opCtx, collections, spec);
    tassert(13752500, "SampleManager must always load a sample", sample.has_value());
    return std::move(sample.value());
}

boost::optional<Sample> SampleManager::tryLoad(OperationContext* opCtx,
                                               const MultipleCollectionAccessor& collections,
                                               const SampleSpec& spec) {
    // Try to load a persisted sample only when requested and enabled. Disabling it is not a miss
    // that should enqueue refresh work.
    // TODO SERVER-142447: Add serverStatus observability for bypasses caused by the kill-switch,
    // including per-operation PQS overrides.
    const bool shouldLoadPersistedSample =
        spec.samplingSource == SamplingSourceEnum::kPersistentSample &&
        !QueryKnobConfiguration::get(opCtx).getDisablePersistentStats();
    if (!shouldLoadPersistedSample) {
        return loadOnTheFly(opCtx, collections, spec);
    }

    std::unique_ptr<PersistentSampleLoader> loader =
        makePersistentSampleLoader(opCtx, collections, _yieldPolicy, _customerQueryExpCtx);
    auto loadStatus = loader->tryLoad(spec);
    if (loadStatus.isOK()) {
        return std::move(loadStatus.getValue());
    }

    if (loadStatus.getStatus().code() == ErrorCodes::NoSuchKey) {
        scheduleSamplePersistence(opCtx, collections, spec, _psameQueue);
    } else {
        // TODO SERVER-142448: Decide whether unusable persisted samples should trigger a refresh,
        // deletion, or an assertion failure.
        LOGV2_WARNING(12432806,
                      "Persistent sample not usable; falling back to on-the-fly sampling",
                      "nss"_attr = spec.nss.toStringForErrorMsg(),
                      "error"_attr = loadStatus.getStatus());
    }

    return loadOnTheFly(opCtx, collections, spec);
}

Sample SampleManager::loadOnTheFly(OperationContext* opCtx,
                                   const MultipleCollectionAccessor& collections,
                                   const SampleSpec& spec) {
    SampleSpec onTheFlySpec = spec;
    onTheFlySpec.samplingSource = SamplingSourceEnum::kOnTheFlySample;
    std::unique_ptr<OnTheFlySampleLoader> loader = makeOnTheFlySampleLoader(
        opCtx, collections, _yieldPolicy, _customerQueryExpCtx, onTheFlySpec);
    auto loadStatus = loader->tryLoad(onTheFlySpec);
    uassertStatusOK(loadStatus.getStatus());

    return std::move(loadStatus.getValue());
}

StatusWith<PersistedSampleSummary> SampleManager::refresh(OperationContext* opCtx,
                                                          const SampleSpec& spec) {
    tassert(13097203,
            "refresh() requires a spec that requests a random on-the-fly sample",
            spec.samplingSource == SamplingSourceEnum::kOnTheFlySample &&
                spec.sampleGenerationMethod == SamplingCEMethodEnum::kRandom);

    tassert(13786901, "refresh() requires a spec that has 'expectedUuid' set", spec.expectedUuid);

    // TODO SERVER-139904: Consider acquiring the source collection by UUID so a rename within
    // the database doesn't invalidate the request.
    auto sourceCollection = acquireCollectionMaybeLockFree(
        opCtx,
        CollectionAcquisitionRequest::fromOpCtx(
            opCtx, spec.nss, AcquisitionPrerequisites::kRead, spec.expectedUuid));

    uassertStatusOK(checkSampleCanBePersisted(sourceCollection.getCollectionPtr(), spec.nss));

    const UUID collectionUuid = sourceCollection.getCollectionPtr()->uuid();
    MultipleCollectionAccessor collections(std::move(sourceCollection));
    Sample sample = loadOnTheFly(opCtx, collections, spec);
    // Release the source collection before persisting the sample since it is no longer needed.
    collections.clear();

    return persistAndReplaceExisting(opCtx, spec, sample, collectionUuid, Date_t::now());
}

Status SampleManager::refreshAllStatsForColl(OperationContext* opCtx,
                                             const NamespaceStringOrUUID& nssOrUUID) {
    tassert(13542600,
            "Refreshing every statistic of a collection requires its UUID",
            nssOrUUID.isUUID());

    boost::optional<CollectionAcquisition> sourceCollection;
    try {
        sourceCollection =
            acquireCollectionMaybeLockFree(opCtx,
                                           CollectionAcquisitionRequest::fromOpCtx(
                                               opCtx, nssOrUUID, AcquisitionPrerequisites::kRead));
    } catch (const ExceptionFor<ErrorCodes::NamespaceNotFound>&) {
        // The collection was dropped or renamed to another database.
    }
    if (!sourceCollection) {
        // The collection has been either
        // 1. dropped so there is nothing to refresh. A drop task should follow.
        // 2. renamed to another database so it has a new UUID. We should transfer it.
        // TODO SERVER-141744 transfer stats and staleness on collections renamed across
        // databases.
        return Status::OK();
    }

    auto hasSamplePages =
        hasPersistentSamplePages(opCtx, sourceCollection->nss().dbName(), nssOrUUID.uuid());
    if (!hasSamplePages.isOK()) {
        return hasSamplePages.getStatus();
    }
    if (!hasSamplePages.getValue()) {
        // There are no persistent sample pages for this collection, so there is nothing to refresh.
        return Status::OK();
    }

    const size_t requestedSampleSize = calculatePersistentSampleSize(
        sourceCollection->getCollectionPtr()->getPersistentStatsConfig(),
        QueryKnobConfiguration(query_settings::QuerySettings{}));
    const auto spec = makePersistentSampleRequestSpec(
        sourceCollection->nss(), nssOrUUID.uuid(), requestedSampleSize);

    // Release the source collection before refreshing: persistence needs global IX, which cannot be
    // upgraded from the lock-free read's global IS lock.
    sourceCollection.reset();

    return refresh(opCtx, spec).getStatus();
}

StatusWith<PersistedSampleSummary> SampleManager::persistAndReplaceExisting(
    OperationContext* opCtx,
    const SampleSpec& spec,
    const Sample& sample,
    const UUID& collectionUuid,
    Date_t createdAt) {
    const SamplingTechniqueEnum actualSamplingMethod = sample.technique();
    // A full collection scan is performed whenever sample size is >= collection size regardless
    // of requested sampling method, so the value persisted in the sample doc should still
    // reflect the requested method in this case. Otherwise it should reflect the actual method
    // used.
    // TODO SERVER-129240
    const SamplingTechniqueEnum samplingMethodToPersist =
        actualSamplingMethod == SamplingTechniqueEnum::kFullCollScan
        ? samplingMethodToTechnique(spec.sampleGenerationMethod)
        : actualSamplingMethod;

    // The sample's docs are copied into pages to be persisted, so preemptively account for this
    // extra memory usage before continuing.
    const SimpleMemoryUsageToken memoryToken = chargeSampleMemory(opCtx, sample.memoryBytes());

    // If it's a full coll scan, shuffle the sample to avoid bias towards the beginning of the
    // collection when a prefix of the sample is used.
    std::vector<BSONObj> docsToPersist = sample.docs();
    if (actualSamplingMethod == SamplingTechniqueEnum::kFullCollScan) {
        std::shuffle(
            docsToPersist.begin(), docsToPersist.end(), opCtx->getClient()->getPrng().urbg());
    }

    if (MONGO_unlikely(hangBeforePersistingSample.shouldFail())) {
        hangBeforePersistingSample.pauseWhileSet();
    }

    // Check the flag and create the collection under an FCV region, so that a downgrade which drops
    // this collection cannot land in between and leave the sample behind.
    // TODO SERVER-124336: Remove this region once featureFlagPersistentStats is removed.
    const NamespaceString samplesNss =
        NamespaceStringUtil::deserialize(spec.nss.dbName(), kSamplesCollectionName);
    {
        FixedFCVRegion fcvRegion(opCtx);
        uassert(ErrorCodes::CommandNotSupported,
                "The analyze command with the sample statType requires featureFlagPersistentStats "
                "to be enabled",
                feature_flags::gFeatureFlagPersistentStats.isEnabled(
                    VersionContext::getDecoration(opCtx), fcvRegion->acquireFCVSnapshot()));

        auto createCollectionStatus = repl::StorageInterface::get(opCtx)->createCollection(
            opCtx,
            samplesNss,
            CollectionOptions{.clusteredIndex = clustered_util::makeDefaultClusteredIdIndex()});
        if (createCollectionStatus != ErrorCodes::NamespaceExists) {
            uassertStatusOK(createCollectionStatus);
        }
    }

    // Helper method to run a lambda within a unit of work
    const auto runAtomicTransaction = [&opCtx]<typename F>(F&& transactionFn) {
        WriteUnitOfWork wuow(opCtx, WriteUnitOfWork::atomicGroup);
        transactionFn();
        wuow.commit();
    };

    const auto collection =
        acquireCollection(opCtx,
                          CollectionAcquisitionRequest::fromOpCtx(
                              opCtx, samplesNss, AcquisitionPrerequisites::kWrite),
                          MODE_IX);
    uassert(12844400,
            str::stream() << "Sample collection " << samplesNss.toStringForErrorMsg()
                          << " does not exist",
            collection.exists());

    tassert(13097201,
            "Samples collection must be clustered on _id",
            collection.getCollectionPtr()->isClustered());

    uint64_t genId = 0;
    std::vector<RecordId> previousDocsRecordIds;
    size_t pagesPersisted = 0;
    size_t totalBytesPersisted = 0;
    // Tracks the actual number of docs persisted for server status metric on successful upsert.
    size_t docsPersistedCount = 0;

    size_t genIdAlreadyBookedInstancesCount = 0;
    // A concurrent writer of the same generation makes the insert conflict, so the retry picks
    // the next one.
    // Any document potentially inserted will be deleted later as it belongs to a previous
    // generation.
    writeConflictRetry(opCtx, "analyzePersistSample", samplesNss, [&] {
        try {
            auto [found, nextGenId] = findPersistentSampleGenIds(opCtx, collection, collectionUuid);

            hangAfterFindingMaxPersistentSampleGenId.pauseWhileSet(opCtx);

            std::vector<BSONObj> pageDocs = makePersistentSamplePageDocs(collectionUuid,
                                                                         samplingMethodToPersist,
                                                                         actualSamplingMethod,
                                                                         spec.requestedSampleSize,
                                                                         nextGenId,
                                                                         docsToPersist,
                                                                         createdAt);
            pagesPersisted = pageDocs.size();
            totalBytesPersisted = 0;
            docsPersistedCount = 0;
            for (const auto& pageDoc : pageDocs) {
                totalBytesPersisted += pageDoc.objsize();
                const BSONElement docsField = pageDoc.getField(PersistentSampleDoc::kDocsFieldName);
                tassert(13106002,
                        str::stream()
                            << "Expected " << PersistentSampleDoc::kDocsFieldName
                            << " to be an array, but found " << typeName(docsField.type()),
                        docsField.type() == BSONType::array);
                // kDocsFieldName is an array and nFields return its size
                docsPersistedCount += static_cast<size_t>(docsField.Obj().nFields());

                // Write each document, one transaction at a time. If there are
                // write conflicts, they will only happen on page 0, when two threads
                // may be trying to write the same gen_id. Past that point, each
                // thread has "secured" its own gen_id and should not encounter write conflicts.
                runAtomicTransaction([&opCtx, &collection, &pageDoc] {
                    uassertStatusOK(
                        collection_internal::insertDocument(opCtx,
                                                            collection.getCollectionPtr(),
                                                            InsertStatement(pageDoc),
                                                            /*opDebug=*/nullptr));
                });
                hangAfterInsertingPersistentSamplePage.executeIf(
                    [&](const BSONObj&) {
                        hangAfterInsertingPersistentSamplePage.pauseWhileSet(opCtx);
                    },
                    [&](const BSONObj& data) {
                        return data["genId"].safeNumberLong() == static_cast<long long>(nextGenId);
                    });
            }

            // Now that we know that all transactions exited correctly, signal that
            // the written genId is the newly chosen one
            genId = nextGenId;
            previousDocsRecordIds = std::move(found);
        } catch (const ExceptionFor<ErrorCodes::WriteConflict>&) {
            ++genIdAlreadyBookedInstancesCount;
            throw;
        }
    });

    hangBeforeDeletingPreviousPersistentSampleGenerations.pauseWhileSet(opCtx);

    size_t documentAlreadyDeletedInstancesCount = 0;
    // Delete all other found generations, skipping those just inserted
    for (const auto& recordId : previousDocsRecordIds) {
        try {
            runAtomicTransaction([&opCtx, &collection, &recordId, &genId] {
                Snapshotted<BSONObj> page;
                if (!collection.getCollectionPtr()->findDoc(opCtx, recordId, &page)) {
                    // A concurrent analyze that found the same generations may have already
                    // deleted this page. Needs to stay here to cover the case where a concurrent
                    // operation deleted this same page before we hold the snapshot.
                    return;
                }
                hangAfterFindingPersistentSamplePageToDelete.executeIf(
                    [&](const BSONObj&) {
                        hangAfterFindingPersistentSamplePageToDelete.pauseWhileSet(opCtx);
                    },
                    [&](const BSONObj& data) {
                        return data["genId"].safeNumberLong() == static_cast<long long>(genId);
                    });
                collection_internal::deleteDocument(opCtx,
                                                    collection.getCollectionPtr(),
                                                    std::move(page),
                                                    /* stmtId= */ kUninitializedStmtId,
                                                    recordId,
                                                    /* opDebug= */ nullptr);
            });
        } catch (const ExceptionFor<ErrorCodes::WriteConflict>&) {
            // A concurrent thread deleted the document we were trying to delete.
            ++documentAlreadyDeletedInstancesCount;
        }
    }

    persistSampleWriteConflictsHistogram.increment(genIdAlreadyBookedInstancesCount);
    persistSampleDeleteWriteConflictsHistogram.increment(documentAlreadyDeletedInstancesCount);

    return PersistedSampleSummary{.samplingMethod = actualSamplingMethod,
                                  .genId = genId,
                                  .docsPersisted = docsPersistedCount,
                                  .pagesPersisted = pagesPersisted,
                                  .bytesPersisted = totalBytesPersisted};
}

}  // namespace mongo::ce
