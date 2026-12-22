// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/exec/single_doc_lookup/sbe_single_document_lookup_executor.h"

#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/curop_failpoint_helpers.h"
#include "mongo/db/exec/single_doc_lookup/collection_acquirer.h"
#include "mongo/db/exec/single_doc_lookup/local_lookup_util.h"
#include "mongo/db/matcher/expression_leaf.h"
#include "mongo/db/pipeline/expression_context_builder.h"
#include "mongo/db/query/canonical_query.h"
#include "mongo/db/query/collation/collation_index_key.h"
#include "mongo/db/query/collection_query_info.h"
#include "mongo/db/query/compiler/rewrites/matcher/expression_parameterization.h"
#include "mongo/db/query/find_command.h"
#include "mongo/db/query/multiple_collection_accessor.h"
#include "mongo/db/query/plan_summary_stats_visitor.h"
#include "mongo/db/query/plan_yield_policy_sbe.h"
#include "mongo/db/query/query_planner.h"
#include "mongo/db/query/query_planner_params.h"
#include "mongo/db/query/stage_builder/sbe/builder.h"
#include "mongo/db/query/stage_builder/sbe/gen_helpers.h"
#include "mongo/db/query/stage_builder/stage_builder_util.h"
#include "mongo/db/query/util/validate_id.h"
#include "mongo/db/record_id_helpers.h"
#include "mongo/db/shard_role/shard_catalog/clustered_collection_util.h"
#include "mongo/db/shard_role/shard_catalog/collection_uuid_mismatch.h"
#include "mongo/db/shard_role/shard_catalog/index_descriptor.h"
#include "mongo/db/shard_role/shard_catalog/scoped_collection_metadata.h"
#include "mongo/db/storage/key_string/key_string.h"
#include "mongo/logv2/log.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/scopeguard.h"
#include "mongo/util/str.h"
#include "mongo/util/timer.h"

#include <string_view>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQuery

using namespace std::literals::string_view_literals;

namespace mongo::exec::agg {

MONGO_FAIL_POINT_DEFINE(hangAfterAcquiringCollectionResourcesInSBESingleDocumentLookupExecutor);

namespace {

// True when the _id value can be resolved through the SBE fast path. validIdField() refuses
// regex, array and undefined (the same check an _id passed at insert time; a real
// documentKey._id always passes, so this only guards a malformed caller).
//
// isEligibleForComparisonAutoParameterization() additionally refuses any type whose equality
// cannot be answered from the bounds slots alone. This executor caches one plan and rebinds only
// the bounds slots per lookup, so it needs the same "safe to substitute a different literal of this
// type" guarantee auto-parameterization relies on.
//
// Compound (object) _id is carved back in. The shared predicate,
// isEligibleForComparisonAutoParameterization(), is applied to all of $eq/$lt/$gt, etc, and is
// built for cross-query SBE plan sharing, for the case where bools, empty strings, or object
// bounds can change which/how many intervals the bounds can have. This executor only builds $eq,
// and a top-level object _id is a single literal seeked as one exact KeyString/RecordId bound, so
// none of the above motives apply.
bool canLookupId(const BSONObj& idFilter) {
    const BSONElement& idElem = idFilter.firstElement();
    if (!validIdField(idElem).isOK()) {
        return false;
    }
    return isEligibleForComparisonAutoParameterization(idElem) || idElem.type() == BSONType::object;
}

// Builds the CanonicalQuery once for a lookup against 'nss'.
std::unique_ptr<CanonicalQuery> buildCanonicalQuery(OperationContext* opCtx,
                                                    const NamespaceString& nss,
                                                    const BSONObj& filter,
                                                    const CollatorInterface* defaultCollator) {
    auto findCmd = std::make_unique<FindCommandRequest>(nss);
    findCmd->setFilter(filter);

    auto cq = std::make_unique<CanonicalQuery>(CanonicalQueryParams{
        .expCtx = ExpressionContextBuilder{}.fromRequest(opCtx, *findCmd).build(),
        .parsedFind = ParsedFindCommandParams{std::move(findCmd)},
    });

    // The find command carries no collation, so adopt the collection's default collation.
    if (defaultCollator) {
        cq->setCollator(defaultCollator->clone());
    }

    // The match expression is always an _id equality (built by hand), so use static_cast to get
    // the EqualityMatchExpression and assign it a stable InputParamId. This makes the SBE plan
    // compiler create a rebindable slot; SlotBinder::bind later rebinds it per documentKey.
    auto* root = cq->getPrimaryMatchExpression();
    if (!root || root->matchType() != MatchExpression::EQ) {
        LOGV2_WARNING(13408004,
                      "SbeSingleDocumentLookupExecutor: unexpected filter shape, cannot "
                      "parameterize for SBE fast path; falling back to aggregation engine",
                      "filter"_attr = filter);
        return nullptr;
    }
    auto* eqExpr = static_cast<EqualityMatchExpression*>(root);
    eqExpr->setInputParamId(0);
    cq->addMatchParams({eqExpr});
    return cq;
}

// Describes to the eligibility what a freshly-acquired collection handle should be reported as
// held, so later lookups within the same window can skip routing. A sharded collection still needs
// an ownership check against its pinned filter. Both unsharded collections (untracked and
// unsplittable) are local by construction once held, so they collapse to
// HeldUnshardedCollectionLocally.
LocalLookupEligibility::AcquisitionState acquisitionStateFor(
    const CollectionAcquirer::Handle& collectionAcquisition) {
    const auto& acquisition = collectionAcquisition.collection();
    if (acquisition.getShardingDescription().isSharded()) {
        const auto& filter = acquisition.getShardingFilter();
        tassert(
            12952809, "sharded acquisition is missing its ownership filter", filter.has_value());
        return LocalLookupEligibility::HeldShardedCollection{*filter};
    }
    return LocalLookupEligibility::HeldUnshardedCollectionLocally{};
}

bool isExecutorInvalidated(const CollectionAcquirer::Handle& coll,
                           const UUID& planUUID,
                           size_t planVersion) {
    if (!coll.exists()) {
        return true;
    }
    const auto& collPtr = coll.getCollectionPtr();
    return planUUID != coll.uuid() ||
        planVersion != CollectionQueryInfo::get(collPtr).getPlanCacheInvalidatorVersion();
}

}  // namespace

// --- SlotBinder ---

boost::optional<SbeSingleDocumentLookupExecutor::SlotBinder>
SbeSingleDocumentLookupExecutor::SlotBinder::make(const stage_builder::PlanStageData& data) {
    const auto& staticData = *data.staticData;
    const bool isClustered = !staticData.clusteredCollBoundsInfos.empty();
    const bool isIxscan = !staticData.indexBoundsEvaluationInfos.empty();

    // Exactly one of the two bound forms must be present. Mixing or absence is a shape we don't
    // recognize. The _id-only filter we feed the planner produces exactly one of these.
    if (isClustered == isIxscan) {
        return boost::none;
    }

    // Clustered collection. Bounded STAGE_COLLSCAN with min/max RecordId slots. Cluster
    // key is the _id field; the documentKey value may be scalar or compound BSON.
    if (isClustered) {
        if (staticData.clusteredCollBoundsInfos.size() != 1) {
            return boost::none;
        }
        const auto& info = staticData.clusteredCollBoundsInfos.front();
        if (!info.minRecord || !info.maxRecord) {
            return boost::none;
        }
        if (staticData.clusterKeyFieldName != "_id"sv) {
            return boost::none;
        }

        return SlotBinder{
            .kind = Kind::kClusteredRecordIdPair,
            .slotA = *info.minRecord,
            .slotB = *info.maxRecord,
            .collator = staticData.ccCollator.get(),
        };
    }

    // Non-clustered collection. _id_ IXSCAN with a SingleIntervalPlan slot pair.
    if (staticData.indexBoundsEvaluationInfos.size() != 1) {
        return boost::none;
    }
    const auto& info = staticData.indexBoundsEvaluationInfos.front();
    if (info.index.keyPattern.nFields() != 1) {
        return boost::none;
    }
    if (!std::holds_alternative<stage_builder::ParameterizedIndexScanSlots::SingleIntervalPlan>(
            info.slots.slots)) {
        return boost::none;
    }
    const auto& single =
        std::get<stage_builder::ParameterizedIndexScanSlots::SingleIntervalPlan>(info.slots.slots);

    // Ensure we are using '_id_' index, as only in this case can we rebind with the right value.
    if (!IndexDescriptor::isIdIndexPattern(info.index.keyPattern)) {
        return boost::none;
    }

    return SlotBinder{
        .kind = Kind::kIxscanKeyPair,
        .slotA = single.lowKey,
        .slotB = single.highKey,
        .ksVersion = info.keyStringVersion,
        .ordering = info.ordering,
        .direction = info.direction,
        .collator = info.index.collator,
    };
}

void SbeSingleDocumentLookupExecutor::SlotBinder::bind(const BSONElement& idElem,
                                                       sbe::RuntimeEnvironment* env) const {
    switch (kind) {
        case Kind::kIxscanKeyPair: {
            // Encode collation comparison keys when the _id index is collation-aware (no-op for a
            // simple index: appends the value as-is). This makes the seek bounds match the index's
            // key encoding, mirroring the classic/Express _id path.
            BSONObjBuilder keyBob;
            CollationIndexKey::collationAwareIndexKeyAppend(idElem, collator, &keyBob);
            BSONObj key = keyBob.obj();
            auto [lowKs, highKs] = stage_builder::makeKeyStringPair(key,
                                                                    /*lowKeyInclusive=*/true,
                                                                    key,
                                                                    /*highKeyInclusive=*/true,
                                                                    ksVersion,
                                                                    ordering,
                                                                    /*forward=*/direction == 1);
            env->resetSlot(slotA,
                           sbe::value::TypeTags::keyString,
                           sbe::value::makeKeyString(std::move(lowKs)).second,
                           /*owned=*/true);
            env->resetSlot(slotB,
                           sbe::value::TypeTags::keyString,
                           sbe::value::makeKeyString(std::move(highKs)).second,
                           /*owned=*/true);
            return;
        }
        case Kind::kClusteredRecordIdPair: {
            // record_id_helpers::keyForElem handles both scalar and compound BSON _id. For a point
            // seek the min and max RecordIds are equal.
            //
            // Mirrors record_id_helpers::keyForDoc's insert-time encoding: when the collection has
            // a non-simple collation, the on-disk RecordId was built from the collation comparison
            // key, not the raw value, so the seek key must be transformed the same way to match.
            BSONElement seekElem = idElem;
            BSONObjBuilder collationKeyBob;
            if (collator) {
                CollationIndexKey::collationAwareIndexKeyAppend(idElem, collator, &collationKeyBob);
                seekElem = collationKeyBob.done().firstElement();
            }
            auto rid = record_id_helpers::keyForElem(seekElem);
            auto [minTag, minVal] = sbe::value::makeCopyRecordId(rid);
            env->resetSlot(slotA, minTag, minVal, /*owned=*/true);
            auto [maxTag, maxVal] = sbe::value::makeCopyRecordId(rid);
            env->resetSlot(slotB, maxTag, maxVal, /*owned=*/true);
            return;
        }
    }
    MONGO_UNREACHABLE_TASSERT(12952806);
}

// --- PreparedExecutor ---

boost::optional<SbeSingleDocumentLookupExecutor::PreparedExecutor>
SbeSingleDocumentLookupExecutor::PreparedExecutor::make(OperationContext* opCtx,
                                                        const CollectionAcquirer::Handle& coll,
                                                        std::unique_ptr<CanonicalQuery> cq,
                                                        bool shouldApplyShardFilter) {
    const NamespaceString& nss = coll.nss();
    MultipleCollectionAccessor collections(coll.collection());

    // Request a shard-filter stage so orphans physically present on this node are dropped, unless
    // the eligibility already resolved ownership from the shard key. Gate on isSharded() the same
    // way get_executor does: requiresShardFiltering() calls getShardKeyPattern(), which invariants
    // on an unsharded collection. When set, the shardFilterer slot is populated from the
    // acquisition by prepareSlotBasedExecutableTree() below.
    const bool applyShardFilter =
        shouldApplyShardFilter && coll.collection().getShardingDescription().isSharded();
    const size_t plannerOptions =
        applyShardFilter ? QueryPlannerParams::INCLUDE_SHARD_FILTER : QueryPlannerParams::DEFAULT;
    auto plannerParams = QueryPlannerParams(QueryPlannerParams::ArgsForSingleCollectionQuery{
        .opCtx = opCtx,
        .canonicalQuery = *cq,
        .collections = collections,
        .plannerOptions = plannerOptions,
        // The planner should enumerate indexes (and produces the index-aware SBE plan) even if the
        // IDHACK path is eligible.
        .alwaysFillOutCollectionInfo = true,
    });

    if (applyShardFilter) {
        // The QueryPlannerParams constructor above runs requiresShardFiltering(), which drops
        // INCLUDE_SHARD_FILTER when the query fully targets one shard by its shard key -- valid
        // only because a shard can't own orphans in its own ranges. That fails here: mongot's
        // index also yields orphan _ids, so an _id equality on an _id-sharded collection would
        // skip filtering. Re-apply the option so the filter is always planned.
        plannerParams.mainCollectionInfo.options |= QueryPlannerParams::INCLUDE_SHARD_FILTER;
        plannerParams.shardKey = coll.getCollectionPtr().getShardKeyPattern().toBSON();
    }

    if (plannerParams.clusteredInfo) {
        // Clustered collection can perform lookup via a bounded collection scan, without any index.
        // Don't offer secondary indexes (e.g. an "_id_hashed" index built to support hashed
        // sharding on this collection) as planning candidates.
        plannerParams.mainCollectionInfo.indexes.clear();
    } else {
        // A non-clustered collection sharded with {_id: "hashed"} carries both the real ascending
        // "_id_" index and a secondary "_id_hashed" index. Ensure the candidate set to contain only
        // _id index explicitly.
        std::erase_if(plannerParams.mainCollectionInfo.indexes, [](const IndexEntry& e) {
            return !IndexDescriptor::isIdIndexPattern(e.keyPattern);
        });
    }

    auto solutions = uassertStatusOK(QueryPlanner::plan(*cq, plannerParams));
    if (solutions.empty()) {
        return boost::none;
    }

    // INTERRUPT_ONLY: the plan stays interruptible but never yields on its own. The acquisition is
    // owned by the caller and dropped only by releaseResources() call.
    auto yieldPolicy = PlanYieldPolicySBE::make(
        opCtx, PlanYieldPolicy::YieldPolicy::INTERRUPT_ONLY, collections, nss);

    auto [root, data] = stage_builder::buildSlotBasedExecutableTree(
        opCtx, collections, *cq, *solutions[0], yieldPolicy.get());

    stage_builder::prepareSlotBasedExecutableTree(opCtx,
                                                  root.get(),
                                                  &data,
                                                  *cq,
                                                  collections,
                                                  yieldPolicy.get(),
                                                  /*preparingFromSbeCache=*/false);

    // Compute the binder. Return boost::none (without constructing anything) on an unsupported plan
    // shape so the caller can fall back cleanly.
    auto binder = SlotBinder::make(data);
    if (!binder) {
        return boost::none;
    }

    // Park the freshly-built plan in the SBE "saved" state. prepareSlotBasedExecutableTree() leaves
    // it runnable.
    root->saveState();

    return PreparedExecutor{
        std::move(root),
        std::move(data),
        std::move(yieldPolicy),
        std::move(cq),
        coll.uuid(),
        CollectionQueryInfo::get(coll.getCollectionPtr()).getPlanCacheInvalidatorVersion(),
        std::move(*binder),
    };
}

// --- SbeSingleDocumentLookupExecutor ---

SingleDocumentLookupExecutor::LookupResult SbeSingleDocumentLookupExecutor::performLookup(
    const boost::intrusive_ptr<ExpressionContext>& expCtx,
    const SingleDocumentLookupTarget& target,
    const Document& documentKey,
    boost::optional<Timestamp> afterClusterTime) {
    OperationContext* opCtx = expCtx->getOperationContext();

    // Timed around the whole eligibility run (not just the terminal attempt) so the recorded
    // latency reflects what the caller actually waited, including any StaleConfig-triggered
    // routing refresh + retry.
    Timer timer;
    // The whole eligibility run (not just the acquisition below) is wrapped: on a sharded cluster,
    // routing itself can throw NamespaceNotFound (e.g. the database was dropped) before the
    // acquisition body ever runs, and that must be mapped to kDocumentNotFound the same way a
    // dropped collection is.
    LookupResult outcome = withCollectionGoneMappedToNotFound([&]() -> LookupResult {
        return _localEligibility->run(
            expCtx,
            target.nss(),
            documentKey,
            _acquisitionState,
            [&](const LocalLookupEligibility::Decision& decision) -> LookupResult {
                // UUID-keyed targets cannot be re-routed on a non-local decision.
                if (!LocalLookupEligibility::isLocal(decision)) {
                    uassert(13996808,
                            "a UUID-keyed updateLookup requires the document to be local",
                            !target.isUUIDKeyed());
                    LOGV2_DEBUG(13408000,
                                3,
                                "SbeSingleDocumentLookupExecutor: documentKey is not locally "
                                "owned, falling back",
                                "nss"_attr = target.nss(),
                                "documentKey"_attr = redact(documentKey.toBson()));
                    return {LookupResult::HandledStatus::kNotHandled, boost::none};
                }

                // Single cleanup point: in case of unexpected exit (e.g. exception) drops all
                // cached state so the next lookup rebuilds.
                ScopeGuard resetOnException([&] { resetCachedState(); });

                // The planner sees an _id-only filter even when the documentKey carries shard-key
                // fields too: _id is unique per shard and the lookup runs locally, so it returns
                // exactly the right document.
                const auto idFilter = makeIdEqualityFilter(documentKey);
                if (!idFilter || !canLookupId(*idFilter)) {
                    LOGV2_DEBUG(12952803,
                                1,
                                "SbeSingleDocumentLookupExecutor: documentKey has no seekable _id",
                                "documentKey"_attr = redact(documentKey.toBson()));
                    return {LookupResult::HandledStatus::kNotHandled, boost::none};
                }

                // Name-keyed only; lambda avoids assigning the non-assignable ScopedSetShardRole.
                const auto shardRoleScope = [&]() -> boost::optional<ScopedSetShardRole> {
                    if (target.isUUIDKeyed()) {
                        return boost::none;
                    }
                    return createScopedShardRole(
                        opCtx, target.nss(), std::get<LocalLookupEligibility::Local>(decision));
                }();

                const CollectionAcquirer::Handle& coll = getOrAcquireCollection(opCtx, target);
                if (!coll.exists()) {
                    // Collection doesn't exist. Early exit as no document can be found.
                    return {LookupResult::HandledStatus::kDocumentNotFound, boost::none};
                }
                assertLocalLookupReadAtOrAfter(opCtx, afterClusterTime);

                // The plan is built against the namespace the acquisition resolved -- for the
                // UUID-keyed form that is the collection's CURRENT name, which is what makes the
                // lookup survive a rename.
                if (MONGO_unlikely(
                        hangAfterAcquiringCollectionResourcesInSBESingleDocumentLookupExecutor
                            .shouldFail())) {
                    CurOpFailpointHelpers::waitWhileFailPointEnabled(
                        &hangAfterAcquiringCollectionResourcesInSBESingleDocumentLookupExecutor,
                        opCtx,
                        "hangAfterAcquiringCollectionResourcesInSBESingleDocumentLookupExecutor",
                        []() {
                            LOGV2(13763701,
                                  "Hanging aggregation after acquiring collection resources in "
                                  "the SBE single document lookup executor");
                        });
                }

                if (!getOrMakeExecutor(
                        opCtx, coll, coll.nss(), *idFilter, shouldApplyShardFilter(target))) {
                    // Planning failed or plan shape is not one SlotBinder supports.
                    LOGV2_DEBUG(13408001,
                                2,
                                "SbeSingleDocumentLookupExecutor: planning failed or produced a "
                                "plan shape SlotBinder does not support, falling back",
                                "nss"_attr = coll.nss(),
                                "idFilter"_attr = redact(*idFilter));
                    return {LookupResult::HandledStatus::kNotHandled, boost::none};
                }

                // Rebind the cached executor's bounds slots to this _id. The value is
                // pre-validated by canLookupId(), so the encoding cannot fail.
                _preparedExecutor->slotBinder.bind(idFilter->firstElement(),
                                                   _preparedExecutor->data.env.runtimeEnv);

                // Publish this lookup to $indexStats. The executor (hence the index used) is known
                // statically, so this needs no runtime stats walk. Keys/docs examined for the sink
                // are folded in separately by writePlanSummaryStats() at teardown.
                auto result = executeOnce(opCtx);
                recordIndexUsage(
                    coll.getCollectionPtr().get(), indexUsageSummary(), _planSummaryStatsSink);
                resetOnException.dismiss();
                return result;
            });
    });

    if (_recorder) {
        switch (outcome.status) {
            case LookupResult::HandledStatus::kDocumentFound:
                _recorder->recordFound(timer.elapsed());
                break;
            case LookupResult::HandledStatus::kDocumentNotFound:
                _recorder->recordNotFound(timer.elapsed());
                break;
            case LookupResult::HandledStatus::kNotHandled:
                _recorder->recordNotHandled();
                break;
        }
    }
    return outcome;
}

CollectionAcquirer::Handle& SbeSingleDocumentLookupExecutor::getOrAcquireCollection(
    OperationContext* opCtx, const SingleDocumentLookupTarget& target) {
    // Acquire on the first call and reuse afterwards.
    if (!_collectionAcquisition) {
        _collectionAcquisition.emplace(_collectionAcquirer->acquireCollection(opCtx, target));
        _acquisitionState = acquisitionStateFor(*_collectionAcquisition);
        return *_collectionAcquisition;
    }

    // The cached acquisition can outlive a DDL rename+recreate that gives the target a fresh
    // UUID. Check for UUID mismatch and throw an exception. In the UUID-keyed form the acquisition
    // was made by UUID, but we still revalidate the cached handle through expectedUUID() so a stale
    // cache cannot return a different collection.
    if (_collectionAcquisition->exists() && target.expectedUUID()) {
        checkCollectionUUIDMismatch(opCtx,
                                    _collectionAcquisition->nss(),
                                    _collectionAcquisition->getCollectionPtr(),
                                    *target.expectedUUID());
    }
    return *_collectionAcquisition;
}

bool SbeSingleDocumentLookupExecutor::shouldApplyShardFilter(
    const SingleDocumentLookupTarget& target) const {
    if (target.isUUIDKeyed()) {
        return false;
    }
    return !_eligibilityChecksShardKeyOwnership;
}

bool SbeSingleDocumentLookupExecutor::getOrMakeExecutor(OperationContext* opCtx,
                                                        const CollectionAcquirer::Handle& coll,
                                                        const NamespaceString& nss,
                                                        const BSONObj& filter,
                                                        bool shouldApplyShardFilter) {
    // First call (or invalidation): build the CanonicalQuery and create the SBE executor once.
    // 'filter' seeds the planner with literal values to generate bounds + IETs from. On subsequent
    // calls the cached executor is reused. SlotBinder::bind() resets the parameterized slots at
    // the current documentKey.
    if (!_preparedExecutor ||
        isExecutorInvalidated(
            coll, _preparedExecutor->collectionUUID, _preparedExecutor->collectionVersion)) {
        resetPlan();

        // If collection pointer is not defined, early exit as executor can not be made.
        const auto& collPtr = coll.getCollectionPtr();
        if (!collPtr) {
            return false;
        }

        // A non-clustered collection is expected to always have its _id index. Its absence
        // means something is wrong, decline.
        const bool isClusteredOnId =
            collPtr->isClustered() && clustered_util::isClusteredOnId(collPtr->getClusteredInfo());
        if (!isClusteredOnId && !collPtr->getIndexCatalog()->haveIdIndex(opCtx)) {
            LOGV2_DEBUG(13082301,
                        1,
                        "SbeSingleDocumentLookupExecutor: missing _id index on "
                        "non-clustered collection, falling back",
                        "nss"_attr = nss);
            return false;
        }

        auto cq = buildCanonicalQuery(opCtx, nss, filter, collPtr->getDefaultCollator());
        if (!cq) {
            return false;
        }
        _preparedExecutor =
            PreparedExecutor::make(opCtx, coll, std::move(cq), shouldApplyShardFilter);
        if (!_preparedExecutor) {
            return false;
        }
        ++_planRebuildCount_forTest;
    }
    return true;
}

SingleDocumentLookupExecutor::LookupResult SbeSingleDocumentLookupExecutor::executeOnce(
    OperationContext* opCtx) {
    using PlanState = PreparedExecutor::PlanState;

    const bool reOpen = (_preparedExecutor->planState != PlanState::kUnopened);
    if (_preparedExecutor->planState != PlanState::kActive) {
        _preparedExecutor->root->restoreState();
    }
    _preparedExecutor->planState = PlanState::kActive;

    auto& root = _preparedExecutor->root;
    root->open(reOpen);
    auto state = root->getNext();
    if (state != sbe::PlanState::ADVANCED) {
        return {LookupResult::HandledStatus::kDocumentNotFound, boost::none};
    }

    // The executor returns the whole document, so the result slot holds a BSONObj. Copy it owned.
    tassert(12952807,
            "SBE plan must have a result slot",
            _preparedExecutor->data.staticData->resultSlot);
    // These plans have no stage that participates with the root ResultInfo, so the result is the
    // result base object itself.
    tassert(13843600,
            "SBE lookup plan must not have result changes",
            !_preparedExecutor->data.staticData->resultChanges);
    auto* resultAccessor = root->getAccessor(_preparedExecutor->data.env.ctx,
                                             *_preparedExecutor->data.staticData->resultSlot);
    auto [resultTag, resultVal] = resultAccessor->getViewOfValue();
    tassert(12952808,
            "SBE lookup result slot must hold a BSONObj",
            resultTag == sbe::value::TypeTags::bsonObject);
    return {LookupResult::HandledStatus::kDocumentFound,
            Document(BSONObj(sbe::value::bitcastTo<const char*>(resultVal)).getOwned())};
}

void SbeSingleDocumentLookupExecutor::releaseResources() noexcept {
    // Reset the state. It will be rebuilt again on the first performLookup() call.
    resetCachedState();
}

PlanSummaryStats SbeSingleDocumentLookupExecutor::indexUsageSummary() const {
    PlanSummaryStats summary;
    // An _id ixscan is the only shape that uses a tracked index. A clustered bounded _id scan is
    // reported as EXPRESS_CLUSTERED_IXSCAN with no index and no collection scan on the Express
    // path, and a clustered collection has no _id_ index registered in the usage tracker at all, so
    // leave the summary empty to match Express and avoid recording a phantom collection scan.
    if (_preparedExecutor->slotBinder.kind == SlotBinder::Kind::kIxscanKeyPair) {
        summary.indexesUsed = {"_id_"};
    }
    return summary;
}

void SbeSingleDocumentLookupExecutor::writePlanSummaryStats() noexcept {
    if (!_planSummaryStatsSink || !_preparedExecutor) {
        return;
    }
    PlanSummaryStats summary;
    PlanSummaryStatsVisitor visitor(summary);
    _preparedExecutor->root->accumulate(kEmptyPlanNodeId, &visitor);
    _planSummaryStatsSink->totalKeysExamined +=
        summary.totalKeysExamined - _preparedExecutor->lastAccumulatedKeysExamined;
    _planSummaryStatsSink->totalDocsExamined +=
        summary.totalDocsExamined - _preparedExecutor->lastAccumulatedDocsExamined;
    _preparedExecutor->lastAccumulatedKeysExamined = summary.totalKeysExamined;
    _preparedExecutor->lastAccumulatedDocsExamined = summary.totalDocsExamined;
}

void SbeSingleDocumentLookupExecutor::resetPlan() noexcept {
    // Write the plan summary stats into the '_planSummaryStatsSink' before destroying the executor.
    writePlanSummaryStats();
    _preparedExecutor.reset();
}

void SbeSingleDocumentLookupExecutor::resetAcquisition() noexcept {
    // Order matters: a sharded '_acquisitionState' holds a reference into the acquisition's
    // ownership filter, so it must be cleared before the acquisition it points into is destroyed.
    _acquisitionState = LocalLookupEligibility::NoHeldAcquisition{};
    _collectionAcquisition.reset();
}

void SbeSingleDocumentLookupExecutor::resetCachedState() noexcept {
    // noexcept because it runs inside the performLookup ScopeGuard during exception unwinding.
    resetPlan();
    resetAcquisition();
}

}  // namespace mongo::exec::agg
