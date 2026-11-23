// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/plan_executor_sbe.h"

#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/bsontypes.h"
#include "mongo/db/exec/document_value/value.h"
#include "mongo/db/exec/sbe/values/bson.h"
#include "mongo/db/exec/sbe/values/result_materializer.h"
#include "mongo/db/namespace_string_util.h"
#include "mongo/db/pipeline/expression_context.h"
#include "mongo/db/query/plan_explainer_factory.h"
#include "mongo/db/query/plan_insert_listener.h"
#include "mongo/db/query/plan_ranking/plan_selection_strategy.h"
#include "mongo/db/query/plan_yield_policy_remote_cursor.h"
#include "mongo/db/query/sbe_plan_ranker.h"
#include "mongo/db/query/stage_builder/sbe/builder.h"
#include "mongo/db/repl/replication_coordinator.h"
#include "mongo/db/storage/recovery_unit.h"
#include "mongo/logv2/log.h"
#include "mongo/platform/compiler.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/time_support.h"

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <tuple>
#include <variant>

#include <boost/none.hpp>
#include <boost/optional/optional.hpp>
#include <boost/smart_ptr/intrusive_ptr.hpp>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQuery


namespace mongo {
using namespace std::literals::string_view_literals;
// This failpoint is defined by the classic executor but is also accessed here.
extern FailPoint planExecutorHangBeforeShouldWaitForInserts;

PlanExecutorSBE::PlanExecutorSBE(OperationContext* opCtx,
                                 std::unique_ptr<CanonicalQuery> cq,
                                 sbe::plan_ranker::CandidatePlan plan,
                                 bool returnOwnedBson,
                                 NamespaceString nss,
                                 bool isOpen,
                                 std::unique_ptr<PlanYieldPolicySBE> yieldPolicy,
                                 boost::optional<size_t> cachedPlanHash,
                                 std::unique_ptr<RemoteCursorMap> remoteCursors,
                                 std::unique_ptr<RemoteExplainVector> remoteExplains,
                                 std::unique_ptr<MultiPlanStage> classicRuntimePlannerStage,
                                 const MultipleCollectionAccessor& mca,
                                 bool usedJoinOpt,
                                 std::vector<JoinOptPlan> rejectedJoinPlans,
                                 boost::optional<PlanExplainerData> maybeExplainData,
                                 boost::optional<PlanSelectionStrategy> planSelectionStrategy)
    : _state{isOpen ? State::kOpened : State::kClosed},
      _opCtx(opCtx),
      _nss(std::move(nss)),
      _collection(mca.getMainCollectionAcquisition()),
      _mustReturnOwnedBson(returnOwnedBson),
      _root{std::move(plan.root)},
      _rootData{std::move(plan.data.stageData)},
      _solution{std::move(plan.solution)},
      _stash{std::move(plan.results)},
      _cq{std::move(cq)},
      _yieldPolicy(std::move(yieldPolicy)),
      _remoteCursors(std::move(remoteCursors)),
      _remoteExplains(std::move(remoteExplains)) {
    tassert(11321400, "nss must not be empty", !_nss.isEmpty());
    tassert(11321401, "plan.root must not be null", _root);
    // Restores rely on the yield policy to check that the plan is still valid, so it is required
    // even for plans that never yield (those use an INTERRUPT_ONLY policy).
    tassert(13650700, "yieldPolicy must not be null", _yieldPolicy);
    auto& env = _rootData.env;
    if (_rootData.staticData->resultSlot) {
        _materializer.emplace(
            stage_builder::bindResultMaterializer(_root.get(), env.ctx, *_rootData.staticData));
    }

    if (auto slot = _rootData.staticData->recordIdSlot) {
        _resultRecordId = _root->getAccessor(env.ctx, *slot);
        uassert(4822866, "Query does not have recordId slot.", _resultRecordId);
    }

    // Clear any formerly registered plans and register '_root' to yield. This is needed because
    // multiple candidate plans may have been registered during runtime planning, before the
    // PlanExecutor was created. All but one candidate plan ('_root') have since been discarded.
    _yieldPolicy->clearRegisteredPlans();
    _yieldPolicy->registerPlan(_root.get());
    const bool isMultiPlan = classicRuntimePlannerStage != nullptr;
    const bool isCachedCandidate = plan.fromPlanCache;
    if (!_cq || !_cq->getExpCtx()->getExplain()) {
        // If we're not in explain mode, there is no need to keep rejected candidate plans around.
        classicRuntimePlannerStage.reset();
    }

    // '_solution' can be a nullptr. The following stunt using the "querySolutionPtr" variable is
    // necessary to pacify a Coverity check.
    const QuerySolution* querySolutionPtr = nullptr;
    if (_solution) {
        _secondaryNssVector = _solution->getAllSecondaryNamespaces(_nss);
        querySolutionPtr = _solution.get();
    }

    _planExplainer = plan_explainer_factory::make(_root.get(),
                                                  _nss,
                                                  &_rootData,
                                                  querySolutionPtr,  ///< May be a nullptr.
                                                  isMultiPlan,
                                                  isCachedCandidate,
                                                  cachedPlanHash,
                                                  _rootData.debugInfo,
                                                  std::move(classicRuntimePlannerStage),
                                                  _remoteExplains.get(),
                                                  usedJoinOpt,
                                                  std::move(rejectedJoinPlans),
                                                  std::move(maybeExplainData),
                                                  planSelectionStrategy);
    _cursorType = _rootData.staticData->cursorType;

    // Decide, once and before execution begins, whether this plan may contribute q-error
    // observations. Tailable and change-stream plans are excluded because their scans are
    // reopened and never have a final cardinality to compare an estimate against; explain is
    // excluded because it reports estimates directly and publishes no query stats.
    // An SBE executor can be built without a CanonicalQuery - join optimization does so even for
    // explain. An exclusion that cannot be evaluated must not be assumed to pass, so eligibility
    // requires positive evidence rather than the absence of a reason to refuse.
    const auto* expCtx = _cq ? _cq->getExpCtx().get() : nullptr;
    const bool qErrorEligible = expCtx && !expCtx->getExplain() &&
        expCtx->getTailableMode() == TailableModeEnum::kNormal && !expCtx->getChangeStreamSpec() &&
        !_cq->getExplain() && !_cq->getFindCommandRequest().getTailable();
    _planExplainer->initQErrorRecorder(_opCtx, qErrorEligible);

    if (_remoteCursors) {
        for (auto& it : *_remoteCursors) {
            if (auto yieldPolicy =
                    dynamic_cast<PlanYieldPolicyRemoteCursor*>(it.second->getYieldPolicy())) {
                yieldPolicy->registerPlanExecutor(this);
            }
        }
    }
}

void PlanExecutorSBE::saveState() {
    // Discard the slots as we won't access them before subsequent PlanExecutorSBE::getNext()
    // method call.
    const bool discardSlotState = true;
    _root->saveState(discardSlotState);
}

void PlanExecutorSBE::restoreState(const RestoreContext& context) {
    _root->restoreState();
    // Restores that do not go through a yield (e.g. at the start of a getMore, or between
    // $cursor batches) bypass PlanYieldPolicySBE::restoreState(), so check here, after the plan's
    // cursors are repositioned, as the yield path does.
    _yieldPolicy->checkConstraintsValid();
}

void PlanExecutorSBE::detachFromOperationContext() {
    tassert(11321402, "_opCtx must not be null", _opCtx);
    _root->detachFromOperationContext();
    _opCtx = nullptr;
}

void PlanExecutorSBE::reattachToOperationContext(OperationContext* opCtx) {
    tassert(11321403, "replacing existing _opCtx", !_opCtx);
    _root->attachToOperationContext(opCtx);
    _opCtx = opCtx;
}

void PlanExecutorSBE::markAsKilled(Status killStatus) {
    invariant(!killStatus.isOK());
    // If killed multiple times, only retain the first status.
    if (_killStatus.isOK()) {
        _killStatus = killStatus;
    }
}

void PlanExecutorSBE::dispose(OperationContext* opCtx) {
    if (_state != State::kClosed) {
        closeRoot(opCtx);
    }

    _isDisposed = true;
}

void PlanExecutorSBE::closeRoot(OperationContext* opCtx) {
    OverdueInterruptCheckAccountingPause overdueInterruptCheckPause(opCtx);
    _root->close();
    _state = State::kClosed;
}

void PlanExecutorSBE::stashResult(const BSONObj& obj) {
    tassert(11321404,
            fmt::format("Expected the _state to be OPENED, but found {}", serializeState(_state)),
            _state == State::kOpened);
    tassert(11321405,
            "Invalid call to PlanExecutorSBE::stashResult() on a disposed executor",
            !_isDisposed);
    _stash.push_front({obj.getOwned(), boost::none});
}

PlanExecutor::ExecState PlanExecutorSBE::getNextDocument(Document& objOut) {
    return getNextImpl(&objOut, nullptr);
}

PlanExecutor::ExecState PlanExecutorSBE::getNext(BSONObj* out, RecordId* dlOut) {
    BSONObj obj;
    auto result = getNextImpl(&obj, dlOut);
    if (out && result == PlanExecutor::ExecState::ADVANCED) {
        *out = std::move(obj);
    }
    return result;
}

template <typename ObjectType, typename BSONTraits = BSONObj::DefaultSizeTrait>
sbe::PlanState fetchNextImpl(sbe::PlanStage* root,
                             sbe::ResultMaterializer* materializer,
                             sbe::value::SlotAccessor* recordIdSlot,
                             ObjectType* out,
                             RecordId* dlOut,
                             bool returnOwnedBson);

template <typename ObjectType>
PlanExecutor::ExecState PlanExecutorSBE::getNextImpl(ObjectType* out, RecordId* dlOut) {
    constexpr bool isDocument = std::is_same_v<ObjectType, Document>;
    constexpr bool isBson = std::is_same_v<ObjectType, BSONObj>;
    static_assert(isDocument || isBson);

    tassert(11321408,
            "Invalid call to PlanExecutorSBE::getNextImpl() on a disposed executor",
            !_isDisposed);

    // TODO SERVER-93079: This function expects to always produce an output document. This could be
    // optimized in the future if we wish to use SBE for count-like queries which do not need to
    // produce any documents.
    tassert(9212602, "fetchNextImpl() expects a non-null object pointer", out);

    checkFailPointPlanExecAlwaysFails(nss());

    if (!_stash.empty()) {
        auto&& [result, recordId] = _stash.front();
        if constexpr (isBson) {
            if (auto* obj = std::get_if<BSONObj>(&result)) {
                *out = std::move(*obj);
            } else {
                *out = std::get<Document>(result).toBson<BSONObj::LargeSizeTrait>();
            }
            // Stashed objects may be overlarge (e.g. the SBE trial executor relaxes the
            // size restriction and stores the returned objects on the stash), so we validate
            // the size of those objects before returning them to the user.
            uassertStatusOK(out->validateBSONObjSize(BSONObj::DefaultSizeTrait::MaxSize));
        } else {
            if (auto* doc = std::get_if<Document>(&result)) {
                *out = std::move(*doc);
            } else {
                *out = Document{std::get<BSONObj>(result)};
            }
        }
        if (dlOut && recordId) {
            *dlOut = std::move(*recordId);
        }
        _stash.pop_front();
        return PlanExecutor::ExecState::ADVANCED;
    } else if (_root->getCommonStats()->isEOF) {
        // If we had stashed elements and consumed them all, but the PlanStage is also
        // already exhausted, we can return EOF straight away. Otherwise, proceed with
        // fetching the next document.
        closeRoot(_opCtx);
        if (!_resumeRecordIdSlot) {
            return PlanExecutor::ExecState::IS_EOF;
        }
    }

    // Capped insert data; declared outside the loop so we hold a shared pointer to the capped
    // insert notifier the entire time we are in the loop. Holding a shared pointer to the capped
    // insert notifier is necessary for the notifierVersion to advance.
    std::unique_ptr<insert_listener::Notifier> notifier;
    if (insert_listener::shouldListenForInserts(_opCtx, _cq.get())) {
        notifier =
            insert_listener::getCappedInsertNotifier(_opCtx, _collection, _yieldPolicy.get());
    }

    for (;;) {
        if (_state == State::kClosed) {
            if (_resumeRecordIdSlot) {
                uassert(4946306,
                        "Collection scan was asked to track resume token, but found a result "
                        "without a valid RecordId",
                        _tagLastRecordId == sbe::value::TypeTags::RecordId ||
                            _tagLastRecordId == sbe::value::TypeTags::Nothing);
                _rootData.env->resetSlot(
                    *_resumeRecordIdSlot, _tagLastRecordId, _valLastRecordId, false);
            }
            _state = State::kOpened;
            _root->open(false);
        }

        tassert(11321409,
                fmt::format("Expected _state to be OPENED but found {}", serializeState(_state)),
                _state == State::kOpened);

        auto result = fetchNextImpl(_root.get(),
                                    _materializer ? &*_materializer : nullptr,
                                    _resultRecordId,
                                    out,
                                    dlOut,
                                    _mustReturnOwnedBson);

        if (result == sbe::PlanState::IS_EOF) {
            closeRoot(_opCtx);

            if (MONGO_unlikely(planExecutorHangBeforeShouldWaitForInserts.shouldFail(
                    [this](const BSONObj& data) {
                        const auto fpNss =
                            NamespaceStringUtil::parseFailPointData(data, "namespace"sv);
                        return fpNss.isEmpty() || _nss == fpNss;
                    }))) {
                LOGV2(5567001,
                      "PlanExecutor - planExecutorHangBeforeShouldWaitForInserts fail point "
                      "enabled. Blocking until fail point is disabled");
                planExecutorHangBeforeShouldWaitForInserts.pauseWhileSet();
            }

            // The !notifier check is necessary because shouldWaitForInserts can return 'true' when
            // shouldListenForInserts returned 'false' (above) in the case of a deadline becoming
            // "unexpired" due to the system clock going backwards.
            if (!notifier ||
                !insert_listener::shouldWaitForInserts(_opCtx, _cq.get(), _yieldPolicy.get())) {
                return PlanExecutor::ExecState::IS_EOF;
            }

            insert_listener::waitForInserts(_opCtx, _yieldPolicy.get(), notifier);
            // There may be more results, keep going.
            continue;
        } else if (_resumeRecordIdSlot) {
            tassert(11052110, "_resultRecordId must not be null", _resultRecordId);

            auto lastRecordId = _resultRecordId->getViewOfValue();
            std::tie(_tagLastRecordId, _valLastRecordId) = {lastRecordId.tag, lastRecordId.value};
        }

        tassert(11052111,
                fmt::format("Expected 'result' to be sbe::PlanState::ADVANCED but found {}",
                            static_cast<int>(result)),
                result == sbe::PlanState::ADVANCED);
        return PlanExecutor::ExecState::ADVANCED;
    }
}

// Explicitly instantiate the only 2 types supported by 'PlanExecutorSBE::getNextImpl'.
template PlanExecutor::ExecState PlanExecutorSBE::getNextImpl<BSONObj>(BSONObj* out,
                                                                       RecordId* dlOut);
template PlanExecutor::ExecState PlanExecutorSBE::getNextImpl<Document>(Document* out,
                                                                        RecordId* dlOut);

Timestamp PlanExecutorSBE::getLatestOplogTimestamp() const {
    return {};
}

BSONObj PlanExecutorSBE::getPostBatchResumeToken() const {
    return {};
}

template <typename ObjectType, typename BSONTraits>
sbe::PlanState fetchNextImpl(sbe::PlanStage* root,
                             sbe::ResultMaterializer* materializer,
                             sbe::value::SlotAccessor* recordIdSlot,
                             ObjectType* out,
                             RecordId* dlOut,
                             bool returnOwnedBson) {
    constexpr bool isDocument = std::is_same_v<ObjectType, Document>;
    constexpr bool isBson = std::is_same_v<ObjectType, BSONObj>;
    static_assert(isDocument || isBson);

    tassert(11052114, "out must not be null", out);
    auto state = root->getNext();

    if (state == sbe::PlanState::IS_EOF) {
        tassert(5609900,
                "Root stage returned EOF but root stage's CommonStats 'isEOF' field is false",
                root->getCommonStats()->isEOF);
        return state;
    }

    tassert(11052115,
            fmt::format("Expected state to be sbe::PlanState::ADVANCED, but found {}",
                        static_cast<int>(state)),
            state == sbe::PlanState::ADVANCED);

    if (materializer) {
        if constexpr (isBson) {
            *out = materializer->toBson(returnOwnedBson);
            // We allow BSONObjs inside the pipeline to exceed BSONObjMaxInternalSize (16MB +
            // 16KB), but once they reach this point we have to make sure they won't be returned
            // to the user.
            uassertStatusOK(out->validateBSONObjSize(BSONTraits::MaxSize));
        } else {
            *out = materializer->toDocument();
        }
    }

    if (dlOut) {
        tassert(11052116, "recordIdSlot must not be null", recordIdSlot);
        auto [tag, val] = recordIdSlot->getViewOfValue();
        if (tag == sbe::value::TypeTags::RecordId) {
            *dlOut = *sbe::value::getRecordIdView(val);
        }
    }
    return state;
}

template sbe::PlanState fetchNextImpl<BSONObj, BSONObj::DefaultSizeTrait>(
    sbe::PlanStage* root,
    sbe::ResultMaterializer* materializer,
    sbe::value::SlotAccessor* recordIdSlot,
    BSONObj* out,
    RecordId* dlOut,
    bool returnOwnedBson);

template sbe::PlanState fetchNextImpl<BSONObj, BSONObj::LargeSizeTrait>(
    sbe::PlanStage* root,
    sbe::ResultMaterializer* materializer,
    sbe::value::SlotAccessor* recordIdSlot,
    BSONObj* out,
    RecordId* dlOut,
    bool returnOwnedBson);

template sbe::PlanState fetchNextImpl<Document>(sbe::PlanStage* root,
                                                sbe::ResultMaterializer* materializer,
                                                sbe::value::SlotAccessor* recordIdSlot,
                                                Document* out,
                                                RecordId* dlOut,
                                                bool returnOwnedBson);

sbe::PlanState fetchNext(sbe::PlanStage* root,
                         sbe::ResultMaterializer* materializer,
                         sbe::value::SlotAccessor* recordIdSlot,
                         Document* out,
                         RecordId* dlOut) {
    // Documents are always owned, so 'returnOwnedBson' has no effect.
    return fetchNextImpl<Document>(
        root, materializer, recordIdSlot, out, dlOut, /*returnOwnedBson=*/true);
}

template <typename BSONTraits>
sbe::PlanState fetchNext(sbe::PlanStage* root,
                         sbe::ResultMaterializer* materializer,
                         sbe::value::SlotAccessor* recordIdSlot,
                         BSONObj* out,
                         RecordId* dlOut,
                         bool returnOwnedBson) {
    return fetchNextImpl<BSONObj, BSONTraits>(
        root, materializer, recordIdSlot, out, dlOut, returnOwnedBson);
}

template sbe::PlanState fetchNext<BSONObj::DefaultSizeTrait>(sbe::PlanStage* root,
                                                             sbe::ResultMaterializer* materializer,
                                                             sbe::value::SlotAccessor* recordIdSlot,
                                                             BSONObj* out,
                                                             RecordId* dlOut,
                                                             bool returnOwnedBson);

template sbe::PlanState fetchNext<BSONObj::LargeSizeTrait>(sbe::PlanStage* root,
                                                           sbe::ResultMaterializer* materializer,
                                                           sbe::value::SlotAccessor* recordIdSlot,
                                                           BSONObj* out,
                                                           RecordId* dlOut,
                                                           bool returnOwnedBson);

std::string_view PlanExecutorSBE::serializeState(PlanExecutorSBE::State state) {
    switch (state) {
        case PlanExecutorSBE::State::kClosed:
            return "CLOSED"sv;
        case PlanExecutorSBE::State::kOpened:
            return "OPENED"sv;
        default:
            MONGO_UNREACHABLE_TASSERT(11321413);
    }
}

}  // namespace mongo
