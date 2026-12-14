// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/base/status.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/db/auth/privilege.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/pipeline/aggregate_command_gen.h"
#include "mongo/db/pipeline/lite_parsed_document_source.h"
#include "mongo/db/pipeline/stage_params.h"
#include "mongo/db/query/explain_options.h"
#include "mongo/db/query/util/deferred.h"
#include "mongo/db/read_concern_support_result.h"
#include "mongo/db/repl/read_concern_level.h"
#include "mongo/stdx/unordered_set.h"
#include "mongo/util/modules.h"

#include <algorithm>
#include <functional>
#include <memory>
#include <string_view>
#include <vector>

#include <boost/optional/optional.hpp>
// IWYU pragma: no_include "ext/alloc_traits.h"

namespace mongo {

class CollectionRoutingInfo;
class CollectionOrViewAcquisition;

using StageSpecs = std::vector<std::unique_ptr<LiteParsedDocumentSource>>;

/**
 * A semi-parsed version of a Pipeline, parsed just enough to determine information like what
 * foreign collections are involved.
 */
class [[MONGO_MOD_PUBLIC]] LiteParsedPipeline {
public:
    /**
     * Constructs a LiteParsedPipeline from the raw BSON stages given in 'request'.
     *
     * May throw a AssertionException if there is an invalid stage specification, although full
     * validation happens later, during Pipeline construction.
     */
    LiteParsedPipeline(const AggregateCommandRequest& request,
                       const bool isRunningAgainstView_ForHybridSearch = false,
                       const LiteParserOptions& options = LiteParserOptions{})
        : LiteParsedPipeline(request.getNamespace(),
                             request.getPipeline(),
                             isRunningAgainstView_ForHybridSearch,
                             options) {}
    /**
     * Constructs a LiteParsedPipeline from the raw BSON stages in 'pipelineStages'.
     *
     * IMPORTANT: Each stage will store BSONElement views into the original BSONObjs, so the
     * caller is responsible for ensuring their lifetimes exceed that of this LiteParsedPipeline.
     * For top-level pipelines where BSON lifetime cannot be guaranteed, call makeOwned() after
     * construction. For subpipelines inside a parent stage's lite parser, use
     * OwnedLiteParsedPipeline instead, which co-locates the owned BSON with the parsed pipeline.
     */
    LiteParsedPipeline(const NamespaceString& nss,
                       const std::vector<BSONObj>& pipelineStages,
                       const bool isRunningAgainstView_ForHybridSearch = false,
                       const LiteParserOptions& options = LiteParserOptions{})
        : _originalParseNss(nss),
          _isRunningAgainstView_ForHybridSearch(isRunningAgainstView_ForHybridSearch) {
        _stageSpecs.reserve(pipelineStages.size());
        for (auto&& rawStage : pipelineStages) {
            _stageSpecs.push_back(LiteParsedDocumentSource::parse(nss, rawStage, options));
        }
    }

    /**
     * Constructs a LiteParsedPipeline from already-parsed StageSpecs without re-parsing. Useful
     * when a desugarer assembles a subpipeline from existing LiteParsedDocumentSources.
     */
    LiteParsedPipeline(NamespaceString nss,
                       StageSpecs stages,
                       bool isRunningAgainstView_ForHybridSearch = false)
        : _stageSpecs(std::move(stages)),
          _originalParseNss(std::move(nss)),
          _isRunningAgainstView_ForHybridSearch(isRunningAgainstView_ForHybridSearch) {
        // _hasChangeStream and _involvedNamespaces are intentionally left at their in-class
        // defaults; they are Deferred and will be computed on demand from _stageSpecs.
    }

    /**
     * Lite-parses 'pipelineStages' (retrying on IFR flag rejections by disabling the corresponding
     * flags in a fresh IFR context) and runs 'postParse' on the result before returning it.
     * 'postParse' may throw to reject the pipeline.
     */
    static LiteParsedPipeline liteParseWithIfrRetry(
        const NamespaceString& nss,
        const std::vector<BSONObj>& pipelineStages,
        const std::function<void(LiteParsedPipeline&)>& postParse);

    /**
     * Copy constructor. Calls clone on each LiteParsedDocumentSource in the pipeline and copies
     * member variables.
     */
    LiteParsedPipeline(const LiteParsedPipeline& other)
        : _originalParseNss(other._originalParseNss),
          _isRunningAgainstView_ForHybridSearch(other._isRunningAgainstView_ForHybridSearch),
          _numPrependedViewStages(other._numPrependedViewStages),
          _userParseNss(other._userParseNss),
          _hasChangeStream(&computeHasChangeStream),
          _involvedNamespaces(&computeInvolvedNamespaces) {

        _stageSpecs.reserve(other._stageSpecs.size());
        for (const auto& stage : other._stageSpecs) {
            _stageSpecs.push_back(stage->clone());
        }
    }

    LiteParsedPipeline(LiteParsedPipeline&&) noexcept = default;

    LiteParsedPipeline& operator=(LiteParsedPipeline other) {
        std::swap(_stageSpecs, other._stageSpecs);
        std::swap(_originalParseNss, other._originalParseNss);
        std::swap(_isRunningAgainstView_ForHybridSearch,
                  other._isRunningAgainstView_ForHybridSearch);
        std::swap(_numPrependedViewStages, other._numPrependedViewStages);
        std::swap(_userParseNss, other._userParseNss);
        // _hasChangeStream and _involvedNamespaces are Deferred and will be recomputed on demand,
        // so we just reset them to point to our _stageSpecs.
        _hasChangeStream = Deferred<bool (*)(const StageSpecs&)>(&computeHasChangeStream);
        _involvedNamespaces = Deferred<stdx::unordered_set<NamespaceString> (*)(const StageSpecs&)>(
            &computeInvolvedNamespaces);
        return *this;
    }

    LiteParsedPipeline clone() const {
        return LiteParsedPipeline(*this);
    }

    void appendStage(std::unique_ptr<LiteParsedDocumentSource> stage) {
        _stageSpecs.push_back(std::move(stage));
        resetDeferredCaches();
    }

    /**
     * Returns all foreign namespaces referenced by stages within this pipeline, if any.
     */
    const stdx::unordered_set<NamespaceString>& getInvolvedNamespaces() const {
        return _involvedNamespaces.get(_stageSpecs);
    }

    /**
     * Namespace used as the parse-time primary context for this pipeline's top-level stages (the
     * same `nss` passed to `LiteParsedDocumentSource::parse` when this object was constructed).
     *
     * For nested pipelines (e.g. inside $lookup), this is the namespace those stages were parsed
     * against, such as the foreign collection.
     *
     * Note that this is not a substitute for `getInvolvedNamespaces()` or
     * `getForeignExecutionNamespaces()` because this only returns the namespace this pipeline
     * runs against, and not any namespaces its subpipelines may run against.
     */
    const NamespaceString& getOriginalParseNss() const {
        return _originalParseNss;
    }

    /**
     * The namespace the user named for this pipeline.
     */
    const boost::optional<NamespaceString>& getUserParseNss() const {
        return _userParseNss;
    }

    void setUserParseNss(NamespaceString nss) {
        _userParseNss = std::move(nss);
    }

    /**
     * Returns a vector of the foreign collections(s) referenced by this stage that potentially
     * will be involved in query execution, if any. For example, consider the pipeline:
     *
     * [{$lookup: {from: "bar", localField: "a", foreignField: "b", as: "output"}},
     *  {$unionWith: {coll: "foo", pipeline: [...]}}].
     *
     * Here, "foo" is not considered a foreign execution namespace because "$unionWith" cannot
     * be pushed down into the execution subsystem underneath the leading cursor stage, while
     * "bar" is considered one because "$lookup" can be pushed down in certain cases.
     */
    std::vector<NamespaceStringOrUUID> getForeignExecutionNamespaces() const {
        stdx::unordered_set<NamespaceString> nssSet;
        for (auto&& spec : _stageSpecs) {
            spec->getForeignExecutionNamespaces(nssSet);
        }
        return {nssSet.begin(), nssSet.end()};
    }

    /**
     * Returns true if this is the merging half of a split sharded aggregation, i.e. it begins with
     * a $mergeCursors stage (injected by mongos when dispatching the merge). Such a pipeline is
     * issued by a router even though it carries no shard/database version.
     */
    bool isMergePipeline() const {
        return !_stageSpecs.empty() && _stageSpecs.front()->getParseTimeName() == "$mergeCursors"sv;
    }

    /**
     * Returns a list of the priviliges required for this pipeline.
     */
    PrivilegeVector requiredPrivileges(bool isMongos, bool bypassDocumentValidation) const {
        PrivilegeVector requiredPrivileges;
        for (auto&& spec : _stageSpecs) {
            Privilege::addPrivilegesToPrivilegeVector(
                &requiredPrivileges, spec->requiredPrivileges(isMongos, bypassDocumentValidation));
        }

        return requiredPrivileges;
    }

    /**
     * Returns true if the pipeline begins with a $collStats stage.
     */
    bool startsWithCollStats() const {
        return !_stageSpecs.empty() && _stageSpecs.front()->isCollStats();
    }

    /**
     * Returns true if the pipeline begins with a $indexStats stage.
     */
    bool startsWithIndexStats() const {
        return !_stageSpecs.empty() && _stageSpecs.front()->isIndexStats();
    }

    /**
     * Returns true if the pipeline begins with a stage that generates its own data and should run
     * once.
     */
    bool generatesOwnDataOnce() const {
        return !_stageSpecs.empty() && _stageSpecs.front()->generatesOwnDataOnce();
    }

    /**
     * Returns true if the pipeline ends with a write stage.
     */
    bool endsWithWriteStage() const {
        return !_stageSpecs.empty() && _stageSpecs.back()->isWriteStage();
    }

    bool endsWithMergeStage() const {
        return !_stageSpecs.empty() && _stageSpecs.back()->isMergeStage();
    }

    /**
     * Returns true if the pipeline has a $changeStream stage.
     */
    bool hasChangeStream() const {
        return _hasChangeStream.get(_stageSpecs);
    }

    /**
     * Returns true if the pipeline has a search stage.
     */
    bool hasSearchStage() const {
        return std::any_of(_stageSpecs.begin(), _stageSpecs.end(), [](auto&& spec) {
            return spec->isSearchStage();
        });
    }

    /**
     * Returns true if the pipeline has a vector search stage.
     */
    bool hasExtensionVectorSearchStage() const {
        return std::any_of(_stageSpecs.begin(), _stageSpecs.end(), [](auto&& spec) {
            return spec->hasExtensionVectorSearchStage();
        });
    }

    /**
     * Returns true if the pipeline has a $search or $searchMeta extension stage.
     */
    bool hasExtensionSearchStage() const {
        return std::any_of(_stageSpecs.begin(), _stageSpecs.end(), [](auto&& spec) {
            return spec->hasExtensionSearchStage();
        });
    }

    /**
     * Returns true iff the pipeline has a $rankFusion or $scoreFusion stage.
     */
    bool hasHybridSearchStage() const {
        return std::any_of(_stageSpecs.begin(), _stageSpecs.end(), [](auto&& spec) {
            return spec->isHybridSearchStage();
        });
    }

    /**
     * Returns true if the pipeline has a stage backed by mongot.
     */
    bool hasMongotStage() const {
        return hasSearchStage() || hasHybridSearchStage() || hasExtensionSearchStage() ||
            hasExtensionVectorSearchStage();
    }

    /**
     * Returns true if the pipeline starts with a $currentOp stage.
     */
    bool startsWithCurrentOpStage() const {
        return !_stageSpecs.empty() && _stageSpecs.front()->isCurrentOpStage();
    }

    /**
     * Returns true if any stage in the pipeline is a ranked stage (produces $sortKey metadata) or
     * if the pipeline contains an explicit $sort.
     */
    bool isRankedPipeline() const {
        return std::any_of(_stageSpecs.begin(), _stageSpecs.end(), [](auto&& spec) {
            return spec->isRankedStage();
        });
    }

    /**
     * Returns true if any stage in the pipeline is a scored stage (produces score metadata).
     */
    bool isScoredPipeline() const {
        return std::any_of(_stageSpecs.begin(), _stageSpecs.end(), [](auto&& spec) {
            return spec->isScoredStage();
        });
    }

    /**
     * Returns true if any stage in the pipeline is a scoreDetails stage (produces scoreDetails
     * metadata).
     */
    bool isScoreDetailsPipeline() const {
        return std::any_of(_stageSpecs.begin(), _stageSpecs.end(), [](auto&& spec) {
            return spec->isScoreDetailsStage();
        });
    }

    /**
     * Returns true if all stages in the pipeline are selection stages (they do not modify or
     * transform documents, only retrieve, limit, or order them).
     */
    bool isSelectionPipeline() const {
        return std::all_of(_stageSpecs.begin(), _stageSpecs.end(), [](auto&& spec) {
            return spec->isSelectionStage();
        });
    }

    /**
     * Throws if any stage in the pipeline is not a selection stage. The error message names the
     * offending stage and `parentStageName` (e.g. "$rankFusion"). Used by hybrid search stages
     * to validate input pipelines.
     */
    void validateAllStagesAreSelection(int errorCode, std::string_view parentStageName) const {
        for (const auto& stage : _stageSpecs) {
            uassert(errorCode,
                    str::stream()
                        << parentStageName << " input pipelines must not contain "
                        << stage->getParseTimeName()
                        << " because it modifies or transforms the input documents. Only stages "
                           "that retrieve, limit, or order documents are allowed.",
                    stage->isSelectionStage());
        }
    }

    /**
     * Returns true if the pipeline contains at least one stage that requires the aggregation
     * command to be exempt from ingress admission control.
     */
    bool isExemptFromIngressAdmissionControl() const {
        return std::any_of(_stageSpecs.begin(), _stageSpecs.end(), [](auto&& spec) {
            return spec->isExemptFromIngressAdmissionControl();
        });
    }

    /**
     * Returns true if any of the stages in this pipeline require knowledge of the collection
     * default collation to be successfully parsed, false otherwise. Note that this only applies
     * to top level stages and does not account for subpipelines.
     * TODO SERVER-81991: Delete this function once all unsharded collections are tracked in the
     * sharding catalog as unsplittable along with their collation.
     */
    bool requiresCollationForParsingUnshardedAggregate() const {
        return std::any_of(_stageSpecs.begin(), _stageSpecs.end(), [](auto&& spec) {
            return spec->requiresCollationForParsingUnshardedAggregate();
        });
    }

    /**
     * Returns an error Status if at least one of the stages does not allow the involved
     * namespace 'nss' to be sharded, otherwise returns Status::OK().
     */
    Status checkShardedForeignCollAllowed(const NamespaceString& nss,
                                          bool isMultiDocumentTransaction) const {
        for (auto&& spec : _stageSpecs) {
            if (auto status = spec->checkShardedForeignCollAllowed(nss, isMultiDocumentTransaction);
                !status.isOK()) {
                return status;
            }
        }
        return Status::OK();
    }

    /**
     * Verifies that this pipeline is allowed to run with the specified read concern level.
     */
    ReadConcernSupportResult supportsReadConcern(repl::ReadConcernLevel level,
                                                 bool isImplicitDefault,
                                                 bool explain) const;

    /**
     * Checks that all of the stages in this pipeline are allowed to run with the specified read
     * concern level. Does not do any pipeline global checks.
     */
    ReadConcernSupportResult sourcesSupportReadConcern(repl::ReadConcernLevel level,
                                                       bool isImplicitDefault) const;

    /**
     * Verifies that this pipeline is allowed to run in a multi-document transaction. This
     * ensures that each stage is compatible, and throws a UserException if not. This should
     * only be called if the caller has determined the current operation is part of a
     * transaction.
     */
    void assertSupportsMultiDocumentTransaction(bool explain) const;

    /**
     * Verifies that this pipeline is allowed to run with the read concern from the provided
     * opCtx. Used only when asserting is the desired behavior, otherwise use
     * supportsReadConcern instead.
     */
    void assertSupportsReadConcern(OperationContext* opCtx, bool explain) const;

    /**
     * Perform checks that verify that the LitePipe is valid. Note that this function must be
     * called before forwarding an aggregation command on an unsharded collection, in order to
     * verify that the involved namespaces are allowed to be sharded.
     */
    void verifyIsSupported(OperationContext* opCtx,
                           std::function<bool(OperationContext*, const NamespaceString&)> isSharded,
                           bool explain) const;

    /**
     * Returns true if the first stage in the pipeline does not require an input source.
     */
    bool startsWithInitialSource() const {
        return !_stageSpecs.empty() && _stageSpecs.front()->isInitialSource();
    }

    /**
     * Increments global stage counters corresponding to the stages in this lite parsed
     * pipeline.
     */
    void tickGlobalStageCounters() const;

    /**
     * Verifies that the pipeline contains valid stages. Optionally calls
     * 'validatePipelineStagesforAPIVersion' with 'opCtx'.
     */
    void validate(const OperationContext* opCtx, bool performApiVersionChecks = true) const;

    /**
     * If 'request' has 'allowPartialResults: true', throws InvalidOptions when the pipeline
     * contains a stage for which returning partial results does not make sense (write, change
     * stream, or search stages). This is a no-op when 'allowPartialResults' is unset or false.
     *
     * This is only meaningful on a router.
     */
    void validateAllowPartialResults(const AggregateCommandRequest& request) const;

    /**
     * Validates the pipeline against collection metadata. Checks stage constraints (e.g.
     * canRunOnTimeseries) using the provided collection routing info or acquisition.
     * Mirrors Pipeline::validateWithCollectionMetadata.
     */
    void validateWithCollectionMetadata(const CollectionOrViewAcquisition& collOrView) const;
    void validateWithCollectionMetadata(const CollectionRoutingInfo& cri) const;

    /**
     * Checks that specific stage types are not present in the pipeline that are disallowed
     * in the definition of a view. Recursively checks sub-pipelines.
     */
    void checkStagesAllowedInViewDefinition() const;

    // TODO SERVER-121094 This can be removed once hybrid search desugars into the internal hybrid
    // search stage.
    bool isRunningAgainstView_ForHybridSearch() const {
        return _isRunningAgainstView_ForHybridSearch;
    }

    const StageSpecs& getStages() const {
        return _stageSpecs;
    }

    /**
     * Rejection applies to the command as a whole, so a single bypassing stage exempts the
     * entire pipeline. See LiteParsedDocumentSource::shouldBypassQuerySettingsRejection().
     */
    bool shouldBypassQuerySettingsRejection() const {
        return std::any_of(_stageSpecs.begin(), _stageSpecs.end(), [](const auto& stage) {
            return stage->shouldBypassQuerySettingsRejection();
        });
    }

    /**
     * The number of stages at the front of this pipeline that came from a prepended view definition
     * rather than from the user's request. See '_numPrependedViewStages'.
     *
     * Since getStageParams() emits exactly one StageParams per lite-parsed stage, this is a valid
     * index into the pipeline it returns. It is NOT a valid index into a serialized DocumentSource
     * pipeline, because alias stages ($sortByCount, $bucket, ...) expand only at parse time.
     */
    size_t getNumPrependedViewStages() const {
        return _numPrependedViewStages;
    }

    /**
     * Returns the StageParams for each stage in this pipeline.
     */
    StageParamsPipeline getStageParams() const {
        StageParamsPipeline params;
        params.reserve(_stageSpecs.size());
        for (const auto& stage : _stageSpecs) {
            params.push_back(stage->getStageParams());
        }
        return params;
    }

    /**
     * Returns the pipeline as a BSON array with each stage serialized via toBsonForLog(). Returns
     * none if no stage has custom log serialization (i.e. no extension stages).
     */
    boost::optional<BSONArray> pipelineToBsonForLog() const;

    /**
     * Replaces the stage at 'index' with the stages in 'newSources'. Returns the index after the
     * inserted block.
     */
    size_t replaceStageWith(size_t index,
                            std::vector<std::unique_ptr<LiteParsedDocumentSource>>&& newSources);

    /**
     * Resets the deferred caches for hasChangeStream and involvedNamespaces. Should be called after
     * _stageSpecs has been modified.
     */
    void resetDeferredCaches() {
        _hasChangeStream = Deferred<bool (*)(const StageSpecs&)>(&computeHasChangeStream);
        _involvedNamespaces = Deferred<stdx::unordered_set<NamespaceString> (*)(const StageSpecs&)>(
            &computeInvolvedNamespaces);
    }

    /**
     * Converts all child LiteParsedDocumentSources to own the BSON they hold, similar to
     * BSONObj::getOwned(). This should be called when the source BSONObjs' lifetimes cannot be
     * guaranteed to exceed that of this instance.
     *
     * This recursively makes all stages in subpipelines owned as well. Stages with subpipelines
     * (e.g., LiteParsedDocumentSourceNestedPipelines) override makeOwned() to handle their own
     * subpipelines.
     */
    void makeOwned() {
        for (auto& stage : _stageSpecs) {
            stage->makeOwned();
        }
    }

    /**
     * Applies view semantics to this pipeline.
     *
     * Each stage is given a chance to validate the view or modify itself via its
     * bindResolvedNamespace() override. Whether the view pipeline is automatically prepended is
     * determined solely by the first stage's FirstStageViewApplicationPolicy: if it is
     * kDefaultPrepend (or the pipeline is empty), the desugared view pipeline is cloned and
     * prepended; otherwise it is not.
     *
     * The provided view ResolvedNamespace is not mutated. The resolvedNamespaces map is passed to
     * each stage's bindResolvedNamespace() to provide access to all resolved namespaces in the
     * aggregation. This will be used for view resolution in secondary namespaces (e.g. `from` field
     * in $unionWith or $lookup).
     */
    void handleView(const ResolvedNamespace& view, const ResolvedNamespaceMap& resolvedNamespaces);

    /**
     * Calls bindResolvedNamespace() on each stage in the pipeline.
     */
    void bindResolvedNamespaceToStages(const ResolvedNamespace& view,
                                       const ResolvedNamespaceMap& resolvedNamespaces,
                                       size_t start,
                                       size_t end);

    /**
     * Returns the FirstStageViewApplicationPolicy of the first stage the *user* wrote, skipping
     * over any view-definition stages that handleView() prepended onto this pipeline. Returns
     * kDefaultPrepend if there are no user stages.
     *
     * Never use a prepended view stage's policy to decide whether a view prefix can be discarded;
     * the view would be silently dropped from the query.
     *
     * TODO SERVER-120477 Remove this when legacy mongot is removed.
     */
    FirstStageViewApplicationPolicy getUserFirstStageViewApplicationPolicy() const;

private:
    /**
     * Checks that no stage in the pipeline has canRunOnTimeseries == false.
     */
    void validateTimeseries() const;

    /**
     * Returns true if this pipeline has at least one stage that the user wrote, i.e. one that
     * handleView() did not prepend.
     */
    bool _hasUserStages() const;

    /**
     * Returns the first stage the user wrote, skipping any stages handleView() prepended. Requires
     * _hasUserStages().
     */
    const LiteParsedDocumentSource* _getFirstUserStage() const;

    // This is logically const - any changes to _stageSpecs will invalidate cached copies of
    // "_hasChangeStream" and "_involvedNamespaces" below.
    StageSpecs _stageSpecs;

    NamespaceString _originalParseNss;

    // This variable specifies whether the pipeline is running on a view's namespace. This is
    // currently needed for $rankFusion/$scoreFusion positional validation.
    // TODO SERVER-121094 This can be removed once hybrid search views are validated in
    // LiteParsed using the LiteParsedConstraints.
    bool _isRunningAgainstView_ForHybridSearch = false;

    // Number of stages at the front of '_stageSpecs' that came from a view definition prepended by
    // handleView(), rather than from the pipeline the user wrote. Maintained by _stitchFront() and
    // adjusted by replaceStageWith() when one of those prepended stages is desugared in place. Used
    // by getUserFirstStageViewApplicationPolicy() and getNumPrependedViewStages().
    // TODO SERVER-120477 Remove this when legacy mongot is removed.
    size_t _numPrependedViewStages = 0;

    boost::optional<NamespaceString> _userParseNss;

    /**
     * Prepend 'prefix' stages in front of this pipeline, taking ownership of prefix.
     * Resets any derived caches.
     */
    void _stitchFront(LiteParsedPipeline&& prefix);

    static bool computeHasChangeStream(const StageSpecs& stageSpecs) {
        return std::any_of(stageSpecs.begin(), stageSpecs.end(), [](const auto& spec) {
            return spec->isChangeStream();
        });
    }

    static stdx::unordered_set<NamespaceString> computeInvolvedNamespaces(
        const StageSpecs& stageSpecs) {
        stdx::unordered_set<NamespaceString> involved;
        for (const auto& spec : stageSpecs) {
            auto ns = spec->getInvolvedNamespaces();
            involved.insert(ns.begin(), ns.end());
        }
        return involved;
    }

    Deferred<bool (*)(const StageSpecs&)> _hasChangeStream{&computeHasChangeStream};

    Deferred<stdx::unordered_set<NamespaceString> (*)(const StageSpecs&)> _involvedNamespaces{
        &computeInvolvedNamespaces};
};

}  // namespace mongo
