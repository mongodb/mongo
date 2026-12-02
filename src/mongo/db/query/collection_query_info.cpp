// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/collection_query_info.h"

#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/db/aggregated_index_usage_tracker.h"
#include "mongo/db/exec/index_path_projection.h"
#include "mongo/db/exec/projection_executor.h"
#include "mongo/db/field_ref.h"
#include "mongo/db/fts/fts_spec.h"
#include "mongo/db/index/index_access_method.h"
#include "mongo/db/index/wildcard_access_method.h"
#include "mongo/db/index_names.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/pipeline/transformer_interface.h"
#include "mongo/db/query/collection_index_usage_tracker_decoration.h"
#include "mongo/db/query/compiler/metadata/index_entry.h"
#include "mongo/db/query/compiler/metadata/path_arrayness.h"
#include "mongo/db/query/plan_cache/classic_plan_cache.h"
#include "mongo/db/query/query_execution_knobs_gen.h"
#include "mongo/db/query/query_feature_flags_gen.h"
#include "mongo/db/query/query_integration_knobs_gen.h"
#include "mongo/db/query/query_optimization_knobs_gen.h"
#include "mongo/db/shard_role/shard_catalog/collection.h"
#include "mongo/db/shard_role/shard_catalog/index_catalog.h"
#include "mongo/db/shard_role/shard_catalog/index_catalog_entry.h"
#include "mongo/db/storage/storage_options.h"
#include "mongo/logv2/log.h"
#include "mongo/platform/atomic.h"
#include "mongo/util/assert_util.h"

#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>


#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kStorage

namespace mongo {
namespace {

CoreIndexInfo indexInfoFromIndexCatalogEntry(std::shared_ptr<const IndexCatalogEntry> ice) {
    auto desc = ice->descriptor();
    tassert(11321500, "Index catalog entry descriptor must not be null", desc);

    auto accessMethod = ice->accessMethod();
    tassert(11321501, "Index catalog entry access method must not be null", accessMethod);

    const WildcardProjection* projExec = nullptr;
    if (desc->getIndexType() == IndexType::INDEX_WILDCARD)
        projExec = static_cast<const WildcardAccessMethod*>(accessMethod)->getWildcardProjection();

    return {desc->keyPattern(),
            desc->getIndexType(),
            desc->isSetSparseByUser(),
            IndexEntry::Identifier{desc->indexName()},
            projExec,
            std::move(ice)};
}

}  // namespace

CollectionQueryInfo::PlanCacheState::PlanCacheState()
    : classicPlanCache{static_cast<size_t>(internalQueryCacheMaxEntriesPerCollection.load())} {}

CollectionQueryInfo::PlanCacheState::PlanCacheState(OperationContext* opCtx,
                                                    const Collection* collection)
    : classicPlanCache{static_cast<size_t>(internalQueryCacheMaxEntriesPerCollection.load())},
      planCacheInvalidator{collection, opCtx->getServiceContext()} {
    std::vector<CoreIndexInfo> indexCores;

    // TODO We shouldn't need to include unfinished indexes, but we must here because the index
    // catalog may be in an inconsistent state.  SERVER-18346.
    for (auto&& ice : collection->getIndexCatalog()->getEntriesShared(
             IndexCatalog::InclusionPolicy::kReady | IndexCatalog::InclusionPolicy::kUnfinished)) {
        if (ice->accessMethod()) {
            indexCores.emplace_back(indexInfoFromIndexCatalogEntry(std::move(ice)));
        }
    }

    planCacheIndexabilityState.updateDiscriminators(indexCores);
}

void CollectionQueryInfo::PlanCacheState::clearPlanCache() {
    classicPlanCache.clear();
    planCacheInvalidator.clearPlanCache();
}

CollectionQueryInfo::CollectionQueryInfo() : _planCacheState{std::make_shared<PlanCacheState>()} {}

void CollectionQueryInfo::clearQueryCache(OperationContext* opCtx, const CollectionPtr& coll) {
    // We are operating on a cloned collection, the use_count can only be 1 if we've created a new
    // PlanCache instance for this collection clone. Checking the refcount can't race as we can't
    // start readers on this collection while it is writable
    if (_planCacheState.use_count() == 1) {
        LOGV2_DEBUG(5014501,
                    1,
                    "Clearing plan cache - collection info cache cleared",
                    logAttrs(coll->ns()));

        _planCacheState->clearPlanCache();
    } else {
        LOGV2_DEBUG(5014502,
                    1,
                    "Clearing plan cache - collection info cache reinstantiated",
                    logAttrs(coll->ns()));

        updatePlanCacheIndexEntries(opCtx, coll.get());
    }
}

void CollectionQueryInfo::clearQueryCacheForSetMultikey(const CollectionPtr& coll) const {
    LOGV2_DEBUG(5014500,
                1,
                "Clearing plan cache for multikey - collection info cache cleared",
                logAttrs(coll->ns()));
    _planCacheState->clearPlanCache();
}

void CollectionQueryInfo::updatePlanCacheIndexEntries(OperationContext* opCtx,
                                                      const Collection* coll) {
    _planCacheState = std::make_shared<PlanCacheState>(opCtx, coll);
}

PlanCache* CollectionQueryInfo::getPlanCache() const {
    return &_planCacheState->classicPlanCache;
}

size_t CollectionQueryInfo::getPlanCacheInvalidatorVersion() const {
    return _planCacheState->planCacheInvalidator.versionNumber();
}

const PlanCacheIndexabilityState& CollectionQueryInfo::getPlanCacheIndexabilityState() const {
    return _planCacheState->planCacheIndexabilityState;
}

CollectionQueryInfo::PathArraynessCollectionState::PathArraynessCollectionState()
    : pathArrayness{std::make_shared<PathArrayness>()} {}

CollectionQueryInfo::PathArraynessCollectionState::PathArraynessCollectionState(
    const CollectionQueryInfo::PathArraynessCollectionState& other) {
    auto readLock = other.rwMutex.readLock();
    // Copy other's PathArrayness ptr initially.
    pathArrayness = other.pathArrayness;
    // 'rwMutex' for this instance is default-constructed (not copied).
}

CollectionQueryInfo::PathArraynessCollectionState&
CollectionQueryInfo::PathArraynessCollectionState::operator=(
    const CollectionQueryInfo::PathArraynessCollectionState& other) {
    if (this == &other) {
        return *this;
    }

    // Take snapshot of other's PathArrayness pointer under other's read lock. This protects against
    // any modifications made to other's PathArrayness ptr during this copy constructor.
    // We only copy the shared_ptr reference.
    std::shared_ptr<const PathArrayness> otherPathArrayness;
    {
        auto readLock = other.rwMutex.readLock();
        otherPathArrayness = other.pathArrayness;
    }
    {
        // Copy the other's PathArrayness shared_ptr into "this" PathArrayness under writeLock to
        // prevent concurrent modifications.
        auto writeLock = rwMutex.writeLock();
        pathArrayness = std::move(otherPathArrayness);
    }
    return *this;
}

CollectionQueryInfo::SchemaTypeInfoCollectionState::SchemaTypeInfoCollectionState()
    : schemaConstraints{std::make_shared<SchemaTypeInfo>()} {}

CollectionQueryInfo::SchemaTypeInfoCollectionState::SchemaTypeInfoCollectionState(
    const CollectionQueryInfo::SchemaTypeInfoCollectionState& other) {
    schemaConstraints = other.snapshot();
}

CollectionQueryInfo::SchemaTypeInfoCollectionState&
CollectionQueryInfo::SchemaTypeInfoCollectionState::operator=(
    const CollectionQueryInfo::SchemaTypeInfoCollectionState& other) {
    if (this == &other) {
        return *this;
    }

    replace(other.snapshot());
    return *this;
}

std::shared_ptr<const SchemaTypeInfo> CollectionQueryInfo::SchemaTypeInfoCollectionState::snapshot()
    const {
    auto readLock = rwMutex.readLock();
    return schemaConstraints;
}

void CollectionQueryInfo::SchemaTypeInfoCollectionState::publish(
    pipeline::type_system::Type rootType) {
    auto writeLock = rwMutex.writeLock();
    if (schemaConstraints && schemaConstraints->getRootType() == rootType) {
        return;
    }
    schemaConstraints = std::make_shared<SchemaTypeInfo>(std::move(rootType));
}

void CollectionQueryInfo::SchemaTypeInfoCollectionState::replace(
    std::shared_ptr<const SchemaTypeInfo> schemaTypeInfo) {
    auto writeLock = rwMutex.writeLock();
    schemaConstraints = std::move(schemaTypeInfo);
}

void CollectionQueryInfo::updatePathArraynessForSetMultikey(
    const IndexDescriptor& descriptor, const MultikeyPaths& multikeyPaths) const {
    if (PathArrayness::isIndexEligibleToAddToPathArrayness(descriptor) && !multikeyPaths.empty()) {
        // Acquire a write lock to serialize updates to PathArrayness. This prevents any other
        // operation from concurrently merging new paths into the tree. Within this critical
        // section we deep-copy the existing PathArrayness structure and update it with the
        // new multikey paths. These steps must be performed under the lock because we may
        // need to merge index metadata from two separate document write transactions when
        // multiple indexes are being marked multikey at the same time.
        auto writeLock = _pathArraynessState.rwMutex.writeLock();
        // Create local copy that we modify with new multikey paths.
        auto newPathArrayness =
            std::make_shared<PathArrayness>(*_pathArraynessState.pathArrayness.get());
        newPathArrayness->addPathsFromIndexKeyPattern(
            descriptor.keyPattern(), multikeyPaths, /*isFullRebuild=*/false);
        newPathArrayness->incrementEpoch();
        // Re-assign PathArrayness pointer.
        _pathArraynessState.pathArrayness = std::move(newPathArrayness);
    }
}

void CollectionQueryInfo::rebuildPathArrayness(OperationContext* opCtx, const Collection* coll) {
    auto prevEpoch = _pathArraynessState.pathArrayness->epoch();
    // Create a new pathArrayness that we populate before unseating the shared_ptr.
    auto newPathArrayness = std::make_shared<PathArrayness>(prevEpoch + 1);
    auto ii = coll->getIndexCatalog()->getIndexIterator(IndexCatalog::InclusionPolicy::kReady);
    while (ii->more()) {
        const IndexCatalogEntry* ice = ii->next();
        const auto desc = ice->descriptor();
        if (!PathArrayness::isIndexEligibleToAddToPathArrayness(*desc)) {
            continue;
        }

        MultikeyPaths multikeyPaths;
        coll->isIndexMultikey(opCtx, desc->indexName(), &multikeyPaths);
        // If multikeyPaths is empty then that means we don't support path level index
        // tracking. At that point there is no reason to append this path onto the trie
        // since we should just assume this path is an array.
        if (!multikeyPaths.empty()) {
            newPathArrayness->addPathsFromIndexKeyPattern(
                desc->keyPattern(), multikeyPaths, /*isFullRebuild=*/true);
        }
    }
    // We assume that this method will be called in a thread-safe manner and thus, can safely do
    // this re-assignment without a mutex (see method header comment for more details).
    _pathArraynessState.pathArrayness = std::move(newPathArrayness);
}

std::shared_ptr<const PathArrayness> CollectionQueryInfo::getPathArrayness() const {
    auto readLock = _pathArraynessState.rwMutex.readLock();
    return _pathArraynessState.pathArrayness;
}

void CollectionQueryInfo::rebuildSchemaTypeInfo(OperationContext* opCtx, const Collection* coll) {
    SchemaTypeInfo inferred;
    auto validatorDoc = coll->getValidatorDoc();
    if (!validatorDoc.isEmpty() && coll->getValidationLevel() == ValidationLevelEnum::constraint) {
        auto validatorFilter = coll->getValidatorFilter();
        if (validatorFilter.isOK()) {
            inferred.populateFromValidator(validatorFilter.getValue().get());
        }
    }
    _schemaTypeInfoState.publish(inferred.getRootType());
}

void CollectionQueryInfo::invalidateSchemaTypeInfo() {
    _schemaTypeInfoState.publish(pipeline::type_system::Type::anyObject());
}

std::shared_ptr<const SchemaTypeInfo> CollectionQueryInfo::getSchemaTypeInfo() const {
    return _schemaTypeInfoState.snapshot();
}

void CollectionQueryInfo::init(OperationContext* opCtx, Collection* coll, bool isPointInTimeRead) {
    // Skip registering the index in a --repair, as the server will terminate after
    // the repair operation completes.
    if (storageGlobalParams.repair) {
        LOGV2_DEBUG(7610901, 1, "In a repair, skipping registering indexes");
        return;
    }

    auto ii = coll->getIndexCatalog()->getIndexIterator(IndexCatalog::InclusionPolicy::kReady);
    auto& collectionIndexUsageTracker = CollectionIndexUsageTrackerDecoration::write(coll);
    if (isPointInTimeRead) {
        collectionIndexUsageTracker.disableServerWideIndexCounting();
    }
    while (ii->more()) {
        const IndexDescriptor* desc = ii->next()->descriptor();
        collectionIndexUsageTracker.registerIndex(
            desc->indexName(),
            desc->keyPattern(),
            IndexFeatures::make(desc, coll->ns().isOnInternalDb()));
    }

    rebuildIndexData(opCtx, coll);
    if (feature_flags::gFeatureFlagPathArrayness.isEnabled()) {
        rebuildPathArrayness(opCtx, coll);
    }
    if (feature_flags::gFeatureFlagQueryTypeInference.checkEnabled()) {
        rebuildSchemaTypeInfo(opCtx, coll);
    }
}

void CollectionQueryInfo::rebuildIndexData(OperationContext* opCtx, const Collection* coll) {
    updatePlanCacheIndexEntries(opCtx, coll);
}

}  // namespace mongo
