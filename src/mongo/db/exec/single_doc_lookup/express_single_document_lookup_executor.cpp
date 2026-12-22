// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/exec/single_doc_lookup/express_single_document_lookup_executor.h"

#include "mongo/db/exec/express/plan_executor_express.h"
#include "mongo/db/exec/single_doc_lookup/local_lookup_util.h"
#include "mongo/db/pipeline/expression_context_builder.h"
#include "mongo/db/query/canonical_query.h"
#include "mongo/db/query/collection_index_usage_tracker_decoration.h"
#include "mongo/db/query/find_command.h"
#include "mongo/db/query/plan_explainer.h"
#include "mongo/db/query/plan_summary_stats.h"
#include "mongo/db/shard_role/shard_catalog/clustered_collection_util.h"
#include "mongo/db/shard_role/shard_catalog/operation_sharding_state.h"
#include "mongo/db/shard_role/shard_catalog/scoped_collection_metadata.h"
#include "mongo/logv2/log.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/str.h"
#include "mongo/util/timer.h"

#include <boost/optional/optional.hpp>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQuery

namespace mongo::exec::agg {
namespace {
using namespace std::literals::string_view_literals;

/**
 * Build the Express PlanExecutor for an _id-equality lookup. Returns nullptr if the documentKey
 * carries no _id, or if the collection is non-clustered and missing its _id index.
 */
std::unique_ptr<PlanExecutor, PlanExecutor::Deleter> makeExpressExecutor(
    OperationContext* opCtx,
    const NamespaceString& nss,
    const CollectionAcquirer::Handle& coll,
    const Document& documentKey,
    bool shouldApplyShardFilter) {
    // If collection pointer is not defined, early exit as executor can not be made.
    const auto& collPtr = coll.getCollectionPtr();
    if (!collPtr) {
        return nullptr;
    }

    const auto idFilter = makeIdEqualityFilter(documentKey);
    if (!idFilter) {
        LOGV2_DEBUG(12841302,
                    1,
                    "ExpressSingleDocumentLookupExecutor: documentKey has no _id, falling back",
                    "documentKey"_attr = redact(documentKey.toBson()));
        return nullptr;
    }
    const BSONObj& filter = *idFilter;

    auto findCmd = std::make_unique<FindCommandRequest>(nss);
    findCmd->setFilter(filter);
    auto cq = std::make_unique<CanonicalQuery>(CanonicalQueryParams{
        .expCtx = ExpressionContextBuilder{}.fromRequest(opCtx, *findCmd).build(),
        .parsedFind = ParsedFindCommandParams{std::move(findCmd)},
    });

    // Apply the acquisition's shard filter so orphans physically present on this node are dropped
    // post-read, unless the caller's eligibility has already checked that the shard key belongs to
    // the local shard ('shouldApplyShardFilter' false). For callers running on bare _ids that may
    // include orphans (e.g. $search/$vectorSearch idLookup) it is what drops them. The filter is
    // only defined on sharded collections as getShardingFilter() tasserts otherwise.
    boost::optional<ScopedCollectionFilter> collectionFilter;
    if (shouldApplyShardFilter && coll.collection().getShardingDescription().isSharded()) {
        collectionFilter = coll.collection().getShardingFilter();
    }

    // The find command carries no collation, so adopt the collection's default collation.
    if (cq->getCollator() == nullptr && collPtr->getDefaultCollator()) {
        cq->setCollator(collPtr->getDefaultCollator()->clone());
    }

    const bool isClusteredOnId =
        collPtr->isClustered() && clustered_util::isClusteredOnId(collPtr->getClusteredInfo());

    // A non-clustered collection is expected to always have its _id index. Its absence means
    // something is wrong, decline.
    if (!isClusteredOnId && !collPtr->getIndexCatalog()->haveIdIndex(opCtx)) {
        LOGV2_DEBUG(13082300,
                    1,
                    "ExpressSingleDocumentLookupExecutor: missing _id index on non-clustered "
                    "collection, falling back",
                    "nss"_attr = nss);
        return nullptr;
    }

    return isClusteredOnId ? makeExpressExecutorForFindByClusteredId(opCtx,
                                                                     std::move(cq),
                                                                     coll.collection(),
                                                                     std::move(collectionFilter),
                                                                     /*returnOwnedBson=*/true)
                           : makeExpressExecutorForFindById(opCtx,
                                                            std::move(cq),
                                                            coll.collection(),
                                                            std::move(collectionFilter),
                                                            /*returnOwnedBson=*/true);
}

}  // namespace

SingleDocumentLookupExecutor::LookupResult ExpressSingleDocumentLookupExecutor::performLookup(
    const boost::intrusive_ptr<ExpressionContext>& expCtx,
    const SingleDocumentLookupTarget& target,
    const Document& documentKey,
    boost::optional<Timestamp> afterClusterTime) {
    OperationContext* opCtx = expCtx->getOperationContext();

    // Timed around the whole eligibility run (not just the terminal attempt) so the recorded
    // latency reflects what the caller actually waited, including any StaleConfig-triggered
    // routing refresh + retry.
    Timer timer;

    // Wrap the code behind withCollectionGoneMappedToNotFound() to ensure relevant exceptions are
    // mapped to LookupResult::HandledStatus::kDocumentNotFound.
    LookupResult result = withCollectionGoneMappedToNotFound([&]() -> LookupResult {
        // Express executor does not cache the acquisition and eligibility check is done before
        // acquiring the collection and therefore we always pass NoHeldAcquisition.
        return _localEligibility->run(
            expCtx,
            target.nss(),
            documentKey,
            LocalLookupEligibility::NoHeldAcquisition{},
            [&](const LocalLookupEligibility::Decision& decision) -> LookupResult {
                // UUID-keyed targets cannot be re-routed on a non-local decision.
                if (!LocalLookupEligibility::isLocal(decision)) {
                    uassert(13996801,
                            "a UUID-keyed updateLookup requires the document to be local",
                            !target.isUUIDKeyed());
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

                auto coll = _collectionAcquirer->acquireCollection(opCtx, target);
                if (!coll.exists()) {
                    return {LookupResult::HandledStatus::kDocumentNotFound, boost::none};
                }
                assertLocalLookupReadAtOrAfter(opCtx, afterClusterTime);

                // The plan is built against the namespace the acquisition resolved -- for the
                // UUID-keyed form that is the collection's CURRENT name.
                auto exec = makeExpressExecutor(
                    opCtx, coll.nss(), coll, documentKey, shouldApplyShardFilter(target));
                if (!exec) {
                    return {LookupResult::HandledStatus::kNotHandled, boost::none};
                }

                Document out;
                const auto execState = exec->getNextDocument(out);

                PlanSummaryStats summary;
                exec->getPlanExplainer().getSummaryStats(&summary);
                recordIndexUsage(coll.getCollectionPtr().get(), summary, _planSummaryStatsSink);

                switch (execState) {
                    case PlanExecutor::ExecState::ADVANCED:
                        return {LookupResult::HandledStatus::kDocumentFound, out.getOwned()};
                    case PlanExecutor::ExecState::IS_EOF:
                        return {LookupResult::HandledStatus::kDocumentNotFound, boost::none};
                    default:
                        uasserted(12841303,
                                  str::stream()
                                      << "Unexpected executor state in "
                                         "ExpressSingleDocumentLookupExecutor::performLookup");
                }
            });
    });

    if (_recorder) {
        switch (result.status) {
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
    return result;
}

bool ExpressSingleDocumentLookupExecutor::shouldApplyShardFilter(
    const SingleDocumentLookupTarget& target) const {
    if (target.isUUIDKeyed()) {
        return false;
    }
    return !_eligibilityChecksShardKeyOwnership;
}

}  // namespace mongo::exec::agg
