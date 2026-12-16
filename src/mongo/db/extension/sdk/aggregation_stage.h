// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0
#pragma once
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/extension/public/api.h"
#include "mongo/db/extension/sdk/assert_util.h"
#include "mongo/db/extension/sdk/distributed_plan_logic.h"
#include "mongo/db/extension/sdk/expanded_array_container.h"
#include "mongo/db/extension/sdk/extension_status.h"
#include "mongo/db/extension/sdk/get_next_result.h"
#include "mongo/db/extension/sdk/handle.h"
#include "mongo/db/extension/sdk/negotiated_capability.h"
#include "mongo/db/extension/sdk/operation_metrics_adapter.h"
#include "mongo/db/extension/sdk/query_execution_context_handle.h"
#include "mongo/db/extension/sdk/query_shape_opts_handle.h"
#include "mongo/db/extension/sdk/resolved_namespace.h"
#include "mongo/db/extension/shared/byte_buf.h"
#include "mongo/db/extension/shared/c_api_adapter.h"
#include "mongo/db/extension/shared/extension_status.h"
#include "mongo/db/extension/shared/handle/aggregation_stage/executable_agg_stage.h"
#include "mongo/db/extension/shared/handle/aggregation_stage/parse_node.h"
#include "mongo/db/extension/shared/handle/pipeline_dependencies_handle.h"
#include "mongo/db/extension/shared/handle/pipeline_rewrite_context_handle.h"
#include "mongo/util/modules.h"

#include <memory>
#include <string>
#include <string_view>

#include <fmt/format.h>

namespace mongo::extension::sdk {

// Explicit template instantiations are provided in aggregation_stage.cpp.
extern template void raiiVectorToAbiArray<VariantNodeHandle>(
    std::vector<VariantNodeHandle> inputVector, ::MongoExtensionExpandedArray& outputArray);
extern template void raiiVectorToAbiArray<VariantDPLHandle>(
    std::vector<VariantDPLHandle> inputVector, ::MongoExtensionDPLArray& outputArray);

/**
 * LogicalAggStage is the base class for implementing the
 * ::MongoExtensionLogicalAggStage interface by an extension.
 *
 * An extension must provide a specialization of this base class, and
 * expose it to the host as a ExtensionLogicalAggStageAdapter.
 */
class ExecAggStageBase;
class DistributedPlanLogic;
class LogicalAggStage {
public:
    virtual ~LogicalAggStage() = default;

    std::string_view getName() const {
        return _name;
    }

    virtual BSONObj serialize() const = 0;
    virtual BSONObj explain(const QueryExecutionContextHandle& execCtx,
                            ::MongoExtensionExplainVerbosity verbosity) const = 0;
    virtual std::unique_ptr<ExecAggStageBase> compile() const = 0;
    virtual boost::optional<DistributedPlanLogic> getDistributedPlanLogic() const = 0;
    virtual std::unique_ptr<LogicalAggStage> clone() const = 0;
    /**
     * Returns the filter predicate applied by this stage for shard targeting. Stages that filter
     * documents should override this to enable shard targeting. Returns an empty BSONObj by default
     * (no filter).
     */
    virtual BSONObj getFilter() const {
        return BSONObj();
    }

    /**
     * Returns the BSON sort pattern that this stage produces in its output. Extension stages that
     * output documents in a defined sort order should override this. Returns an empty BSONObj by
     * default (no sort guaranteed).
     *
     * This is distinct from DistributedPlanLogic::sortPattern, which describes the sort order of
     * shard results arriving at the merging node. For source stages (no input required), these two
     * values must be equal; for transform stages they can differ when the merging pipeline changes
     * the sort order.
     */
    virtual BSONObj getSortPattern() const {
        return BSONObj();
    }

    void setExtractedLimitVal_deprecated(boost::optional<long long> extractedLimitVal) {
        _limit = extractedLimitVal;
    }

    /**
     * This is only intended to be used by the $vectorSearch extension stage for the following 2
     * purposes:
     * 1. The extension $vectorSearch should add a $limit to its DistributedPlanLogic’s merging
     * pipeline.
     * 2. The extension $vectorSearch can use the limit to compute the numCandidates:limit ratio
     * metric.
     */
    boost::optional<long long> getExtractedLimitVal() const {
        return _limit;
    }

    /**
     * Returns DocsNeededBounds info for this stage as a BSON-serialized
     * MongoExtensionDocsNeededBoundsInfo. Override to declare how this stage affects pipeline
     * bounds. Return empty BSONObj (the default) to use Unknown bounds.
     */
    virtual BSONObj getDocsNeededBounds() const {
        return BSONObj();
    }

    /**
     * Evaluates the precondition of the rule identified by name. Extensions override this.
     */
    virtual bool evaluatePipelineRewriteRulePrecondition(
        std::string_view ruleName, ConstPipelineRewriteContextHandle pipelineRewriteContext) const {
        return false;
    }

    /**
     * Applies the transform of the rule identified by name. Extensions override this.
     * Returns true if the pipeline was modified.
     */
    virtual bool evaluatePipelineRewriteRuleTransform(
        std::string_view ruleName, PipelineRewriteContextHandle pipelineRewriteContext) {
        return false;
    }

    /**
     * Pushes pipeline dependencies to this source stage. Extensions override this to inspect
     * 'deps' and update internal state.
     */
    virtual void applyPipelineSuffixDependencies(const PipelineDependenciesHandle& deps) {}

    /**
     * Notifies the logical stage that the stream identified by streamType will not produce any more
     * documents.
     */
    virtual void skipStream(::MongoExtensionStreamType streamType) {}

protected:
    LogicalAggStage() = delete;  // No default constructor.
    explicit LogicalAggStage(std::string_view name) : _name(name) {}

    const std::string _name;
    boost::optional<long long> _limit;
};

/**
 * ExtensionLogicalAggStageAdapter is a boundary object representation of a
 * ::MongoExtensionLogicalAggStage. It is meant to abstract away the C++ implementation
 * by the extension and provides the interface at the API boundary which will be called upon by the
 * host. The static VTABLE member points to static methods which ensure the correct conversion from
 * C++ context to the C API context.
 *
 * This abstraction is required to ensure we maintain the public
 * ::MongoExtensionLogicalAggStage interface and layout as dictacted by the public API.
 * Any polymorphic behavior must be deferred to and implemented by the underlying
 * LogicalAggStage.
 */
class ExtensionLogicalAggStageAdapter final
    : public CApiAdapter<ExtensionLogicalAggStageAdapter, ::MongoExtensionLogicalAggStage> {
public:
    MONGO_EXTENSION_ADAPTER_ACTIVE_BASELINE_CAPABILITY_BOUNDS();

    ExtensionLogicalAggStageAdapter(std::unique_ptr<LogicalAggStage> logicalStage)
        : CApiAdapter(&VTABLE), _stage(std::move(logicalStage)) {
        sdk_tassert(11417105, "Provided LogicalAggStage is null", _stage != nullptr);
    }

    ~ExtensionLogicalAggStageAdapter() = default;

    ExtensionLogicalAggStageAdapter(const ExtensionLogicalAggStageAdapter&) = delete;
    ExtensionLogicalAggStageAdapter& operator=(const ExtensionLogicalAggStageAdapter&) = delete;
    ExtensionLogicalAggStageAdapter(ExtensionLogicalAggStageAdapter&&) = delete;
    ExtensionLogicalAggStageAdapter& operator=(ExtensionLogicalAggStageAdapter&&) = delete;

    LogicalAggStage& getImpl() const noexcept {
        return *_stage;
    }

    static ::MongoExtensionLogicalAggStageVTable getVTable() {
        return VTABLE;
    }

private:
    static void _extDestroy(::MongoExtensionLogicalAggStage* extlogicalStage) noexcept {
        delete static_cast<ExtensionLogicalAggStageAdapter*>(extlogicalStage);
    }

    static ::MongoExtensionByteView _extGetName(
        const ::MongoExtensionLogicalAggStage* logicalStage) noexcept {
        return stringViewAsByteView(
            static_cast<const ExtensionLogicalAggStageAdapter*>(logicalStage)->getImpl().getName());
    }

    static MongoExtensionStatus* _extSerialize(
        const ::MongoExtensionLogicalAggStage* extLogicalStage,
        ::MongoExtensionByteBuf** output) noexcept {
        return wrapCXXAndConvertExceptionToStatus([&]() {
            *output = nullptr;

            const auto& impl =
                static_cast<const ExtensionLogicalAggStageAdapter*>(extLogicalStage)->getImpl();

            *output = new ByteBuf(impl.serialize());
        });
    }

    static ::MongoExtensionStatus* _extExplain(
        const ::MongoExtensionLogicalAggStage* extLogicalStage,
        ::MongoExtensionQueryExecutionContext* execCtxPtr,
        ::MongoExtensionExplainVerbosity verbosity,
        ::MongoExtensionByteBuf** output) noexcept {
        return wrapCXXAndConvertExceptionToStatus([&]() {
            *output = nullptr;

            const auto& impl =
                static_cast<const ExtensionLogicalAggStageAdapter*>(extLogicalStage)->getImpl();

            auto execCtx = makeNegotiatedHandle<QueryExecutionContextHandle>(execCtxPtr);
            // Allocate a buffer on the heap. Ownership is transferred to the caller.
            *output = new ByteBuf(impl.explain(execCtx, verbosity));
        });
    };

    static ::MongoExtensionStatus* _extCompile(
        const ::MongoExtensionLogicalAggStage* extLogicalStage,
        ::MongoExtensionExecAggStage** output) noexcept;

    static ::MongoExtensionStatus* _extGetDistributedPlanLogic(
        const ::MongoExtensionLogicalAggStage* extLogicalStage,
        ::MongoExtensionDistributedPlanLogic** output) noexcept {
        return wrapCXXAndConvertExceptionToStatus([&]() {
            *output = nullptr;

            const auto& impl =
                static_cast<const ExtensionLogicalAggStageAdapter*>(extLogicalStage)->getImpl();

            if (auto dpl = impl.getDistributedPlanLogic()) {
                *output = new ExtensionDistributedPlanLogicAdapter(std::move(*dpl));
            }
        });
    }

    static ::MongoExtensionStatus* _extClone(const ::MongoExtensionLogicalAggStage* extLogicalStage,
                                             ::MongoExtensionLogicalAggStage** output) noexcept {
        return wrapCXXAndConvertExceptionToStatus([&]() {
            auto logicalStagePtr =
                static_cast<const ExtensionLogicalAggStageAdapter*>(extLogicalStage)
                    ->getImpl()
                    .clone();

            *output = new ExtensionLogicalAggStageAdapter(std::move(logicalStagePtr));
        });
    }

    static ::MongoExtensionStatus* _extSetVectorSearchLimitForOptimization(
        ::MongoExtensionLogicalAggStage* extLogicalStage, long long* extractedLimitVal) {
        return wrapCXXAndConvertExceptionToStatus([&]() {
            auto& impl = static_cast<ExtensionLogicalAggStageAdapter*>(extLogicalStage)->getImpl();
            impl.setExtractedLimitVal_deprecated(
                extractedLimitVal ? boost::optional<long long>(*extractedLimitVal) : boost::none);
        });
    }

    static ::MongoExtensionStatus* _extEvaluatePipelineRewriteRulePrecondition(
        const ::MongoExtensionLogicalAggStage* extLogicalStage,
        ::MongoExtensionByteView ruleName,
        const ::MongoExtensionPipelineRewriteContext* ctx,
        bool* result) noexcept {
        return wrapCXXAndConvertExceptionToStatus([&]() {
            *result = false;
            auto& adapter = *static_cast<const ExtensionLogicalAggStageAdapter*>(extLogicalStage);
            auto rewriteContext = makeNegotiatedHandle<ConstPipelineRewriteContextHandle>(ctx);
            *result = adapter.getImpl().evaluatePipelineRewriteRulePrecondition(
                byteViewAsStringView(ruleName), rewriteContext);
        });
    }

    static ::MongoExtensionStatus* _extEvaluatePipelineRewriteRuleTransform(
        ::MongoExtensionLogicalAggStage* extLogicalStage,
        ::MongoExtensionByteView ruleName,
        ::MongoExtensionPipelineRewriteContext* ctx,
        bool* result) noexcept {
        return wrapCXXAndConvertExceptionToStatus([&]() {
            *result = false;
            auto& adapter = *static_cast<ExtensionLogicalAggStageAdapter*>(extLogicalStage);
            auto rewriteContext = makeNegotiatedHandle<PipelineRewriteContextHandle>(ctx);
            *result = adapter.getImpl().evaluatePipelineRewriteRuleTransform(
                byteViewAsStringView(ruleName), rewriteContext);
        });
    }

    static ::MongoExtensionStatus* _extGetFilter(
        const ::MongoExtensionLogicalAggStage* extLogicalStage,
        ::MongoExtensionByteBuf** output) noexcept {
        return wrapCXXAndConvertExceptionToStatus([&]() {
            *output = nullptr;

            const auto& impl =
                static_cast<const ExtensionLogicalAggStageAdapter*>(extLogicalStage)->getImpl();

            auto filter = impl.getFilter();
            if (!filter.isEmpty()) {
                // Only return something if we have a non-empty filter. A null output implies no
                // filter. Allocate a buffer on the heap. Ownership is transferred to the caller.
                *output = new ByteBuf(filter);
            }
        });
    }

    static ::MongoExtensionStatus* _extApplyPipelineSuffixDependencies(
        ::MongoExtensionLogicalAggStage* extLogicalStage,
        const ::MongoExtensionPipelineDependencies* deps) noexcept {
        return wrapCXXAndConvertExceptionToStatus([&]() {
            auto& adapter = *static_cast<ExtensionLogicalAggStageAdapter*>(extLogicalStage);
            auto depsHandle = makeNegotiatedHandle<PipelineDependenciesHandle>(deps);
            adapter.getImpl().applyPipelineSuffixDependencies(depsHandle);
        });
    }

    static ::MongoExtensionStatus* _extGetSortPattern(
        const ::MongoExtensionLogicalAggStage* extLogicalStage,
        ::MongoExtensionByteBuf** output) noexcept {
        return wrapCXXAndConvertExceptionToStatus([&]() {
            *output = nullptr;
            const auto& impl =
                static_cast<const ExtensionLogicalAggStageAdapter*>(extLogicalStage)->getImpl();
            auto pattern = impl.getSortPattern();
            if (!pattern.isEmpty()) {
                // Allocate a buffer on the heap. Ownership is transferred to the caller.
                *output = new ByteBuf(pattern);
            }
        });
    }

    static ::MongoExtensionStatus* _extSkipStream(::MongoExtensionLogicalAggStage* extLogicalStage,
                                                  ::MongoExtensionStreamType streamType) noexcept {
        return wrapCXXAndConvertExceptionToStatus([&]() {
            auto& impl = static_cast<ExtensionLogicalAggStageAdapter*>(extLogicalStage)->getImpl();
            impl.skipStream(streamType);
        });
    }

    static ::MongoExtensionStatus* _extGetDocsNeededBounds(
        const ::MongoExtensionLogicalAggStage* extLogicalStage,
        ::MongoExtensionByteBuf** output) noexcept {
        return wrapCXXAndConvertExceptionToStatus([&]() {
            *output = nullptr;
            const auto& impl =
                static_cast<const ExtensionLogicalAggStageAdapter*>(extLogicalStage)->getImpl();
            auto bounds = impl.getDocsNeededBounds();
            if (!bounds.isEmpty()) {
                *output = new ByteBuf(bounds);
            }
        });
    }

    static constexpr ::MongoExtensionLogicalAggStageVTable VTABLE = {
        .destroy = &_extDestroy,
        .get_name = &_extGetName,
        .serialize = &_extSerialize,
        .explain = &_extExplain,
        .compile = &_extCompile,
        .get_distributed_plan_logic = &_extGetDistributedPlanLogic,
        .clone = &_extClone,
        .set_vector_search_limit_for_optimization_deprecated =
            &_extSetVectorSearchLimitForOptimization,
        .evaluate_pipeline_rewrite_rule_precondition = &_extEvaluatePipelineRewriteRulePrecondition,
        .evaluate_pipeline_rewrite_rule_transform = &_extEvaluatePipelineRewriteRuleTransform,
        .get_filter = &_extGetFilter,
        .apply_pipeline_suffix_dependencies = &_extApplyPipelineSuffixDependencies,
        .get_sort_pattern = &_extGetSortPattern,
        .skip_stream = &_extSkipStream,
        .get_docs_needed_bounds = &_extGetDocsNeededBounds};
    std::unique_ptr<LogicalAggStage> _stage;
};

/**
 * AggStageAstNode is the base class for implementing the
 * ::MongoExtensionAggStageAstNode interface by an extension.
 *
 * An extension must provide a specialization of this base class, and
 * expose it to the host as a ExtensionAggStageAstNodeAdapter.
 */
class AggStageAstNode {
public:
    virtual ~AggStageAstNode() = default;


    std::string_view getName() const {
        return _name;
    }

    virtual BSONObj getProperties() const {
        return BSONObj();
    }

    virtual std::unique_ptr<LogicalAggStage> promote(
        const ::MongoExtensionCatalogContext& catalogContext) const = 0;

    virtual std::unique_ptr<AggStageAstNode> clone() const = 0;

    /**
     * Source stages must override this to declare kDoNothing; the host rejects a source stage that
     * leaves the default in place.
     */
    virtual MongoExtensionFirstStageViewApplicationPolicy getFirstStageViewApplicationPolicy()
        const {
        return MongoExtensionFirstStageViewApplicationPolicy::kDefaultPrepend;
    }

    // Note that resolvedNamespace is non-owning, meaning if an extension wants to access the
    // metadata outside of the call to bindResolvedNamespace, it must make its own copy of it. There
    // are no guarantees on the lifetime outside of the scope of this function.
    virtual void bindResolvedNamespace(const ResolvedNamespace& resolvedNamespace) {
        sdk_uassert(13844101,
                    fmt::format("Stage {} does not support views. Attempted to use in view: {}",
                                getName(),
                                resolvedNamespace.viewName()),
                    !_isSourceStage());
    }

private:
    bool _isSourceStage() const {
        auto properties = getProperties();
        auto elt = properties["requiresInputDocSource"];
        return elt.ok() && elt.isBoolean() && !elt.boolean();
    }

protected:
    AggStageAstNode() = delete;  // No default constructor.
    explicit AggStageAstNode(std::string_view name) : _name(name) {}

    const std::string _name;
};

/**
 * ExtensionAggStageAstNodeAdapter is a boundary object representation of a
 * ::MongoExtensionAggStageAstNode. It is meant to abstract away the C++ implementation
 * by the extension and provides the interface at the API boundary which will be called upon by the
 * host. The static VTABLE member points to static methods which ensure the correct conversion from
 * C++ context to the C API context.
 *
 * This abstraction is required to ensure we maintain the public
 * ::MongoExtensionAggStageAstNode interface and layout as dictated by the public API.
 * Any polymorphic behavior must be deferred to and implemented by the underlying
 * AggStageAstNode.
 */
class ExtensionAggStageAstNodeAdapter final
    : public CApiAdapter<ExtensionAggStageAstNodeAdapter, ::MongoExtensionAggStageAstNode> {
public:
    MONGO_EXTENSION_ADAPTER_ACTIVE_BASELINE_CAPABILITY_BOUNDS();

    ExtensionAggStageAstNodeAdapter(std::unique_ptr<AggStageAstNode> astNode)
        : CApiAdapter(&VTABLE), _astNode(std::move(astNode)) {
        sdk_tassert(11417106, "Provided AggStageAstNode is null", _astNode != nullptr);
    }

    ~ExtensionAggStageAstNodeAdapter() = default;

    ExtensionAggStageAstNodeAdapter(const ExtensionAggStageAstNodeAdapter&) = delete;
    ExtensionAggStageAstNodeAdapter& operator=(const ExtensionAggStageAstNodeAdapter&) = delete;
    ExtensionAggStageAstNodeAdapter(ExtensionAggStageAstNodeAdapter&&) = delete;
    ExtensionAggStageAstNodeAdapter& operator=(ExtensionAggStageAstNodeAdapter&&) = delete;

    static ::MongoExtensionAggStageAstNodeVTable getVTable() {
        return VTABLE;
    }

private:
    const AggStageAstNode& getImpl() const noexcept {
        return *_astNode;
    }

    AggStageAstNode& getImpl() noexcept {
        return *_astNode;
    }

    static void _extDestroy(::MongoExtensionAggStageAstNode* extAstNode) noexcept {
        delete static_cast<ExtensionAggStageAstNodeAdapter*>(extAstNode);
    }

    static ::MongoExtensionByteView _extGetName(
        const ::MongoExtensionAggStageAstNode* astNode) noexcept {
        return stringViewAsByteView(
            static_cast<const ExtensionAggStageAstNodeAdapter*>(astNode)->getImpl().getName());
    }

    static ::MongoExtensionStatus* _extGetProperties(
        const ::MongoExtensionAggStageAstNode* astNode,
        ::MongoExtensionByteBuf** properties) noexcept {
        return wrapCXXAndConvertExceptionToStatus([&] {
            *properties = nullptr;

            const auto& impl =
                static_cast<const ExtensionAggStageAstNodeAdapter*>(astNode)->getImpl();

            // Allocate a buffer on the heap. Ownership is transferred to the caller.
            *properties = new ByteBuf(impl.getProperties());
        });
    }

    static ::MongoExtensionStatus* _extPromote(
        const ::MongoExtensionAggStageAstNode* astNode,
        const ::MongoExtensionCatalogContext* catalogContext,
        ::MongoExtensionLogicalAggStage** logicalStage) noexcept {
        return wrapCXXAndConvertExceptionToStatus([&]() {
            sdk_tassert(
                11647801, "Provided catalog context was invalid!", catalogContext != nullptr);
            auto logicalStagePtr =
                static_cast<const ExtensionAggStageAstNodeAdapter*>(astNode)->getImpl().promote(
                    *catalogContext);

            *logicalStage = new ExtensionLogicalAggStageAdapter(std::move(logicalStagePtr));
        });
    }

    static ::MongoExtensionStatus* _extClone(const ::MongoExtensionAggStageAstNode* astNode,
                                             ::MongoExtensionAggStageAstNode** output) noexcept {
        return wrapCXXAndConvertExceptionToStatus([&]() {
            auto astNodePtr =
                static_cast<const ExtensionAggStageAstNodeAdapter*>(astNode)->getImpl().clone();

            *output = new ExtensionAggStageAstNodeAdapter(std::move(astNodePtr));
        });
    }

    static ::MongoExtensionStatus* _extGetFirstStageViewApplicationPolicy(
        const ::MongoExtensionAggStageAstNode* astNode,
        ::MongoExtensionFirstStageViewApplicationPolicy* output) noexcept {
        return wrapCXXAndConvertExceptionToStatus([&]() {
            auto policy = static_cast<const ExtensionAggStageAstNodeAdapter*>(astNode)
                              ->getImpl()
                              .getFirstStageViewApplicationPolicy();
            *output = policy;
        });
    }

    static ::MongoExtensionStatus* _extBindResolvedNamespace(
        ::MongoExtensionAggStageAstNode* astNode,
        const ::MongoExtensionResolvedNamespace* resolvedNamespace) noexcept {
        return wrapCXXAndConvertExceptionToStatus([&]() {
            sdk_tassert(11905600, "Provided view info was invalid", resolvedNamespace != nullptr);
            sdk_tassert(11905604,
                        "If viewPipelineLen is non-zero, viewPipeline must be provided",
                        resolvedNamespace->viewPipelineLen == 0 ||
                            resolvedNamespace->viewPipeline != nullptr);
            std::vector<mongo::BSONObj> stages;
            for (size_t i = 0; i < resolvedNamespace->viewPipelineLen; ++i) {
                stages.emplace_back(bsonObjFromByteView(resolvedNamespace->viewPipeline[i]));
            }
            ResolvedNamespace resolvedNamespaceWrapper = ResolvedNamespace(
                byteViewAsStringView(resolvedNamespace->viewNamespace.databaseName),
                byteViewAsStringView(resolvedNamespace->viewNamespace.collectionName),
                std::move(stages));

            static_cast<ExtensionAggStageAstNodeAdapter*>(astNode)->getImpl().bindResolvedNamespace(
                resolvedNamespaceWrapper);
        });
    }

    static constexpr ::MongoExtensionAggStageAstNodeVTable VTABLE = {
        .destroy = &_extDestroy,
        .get_name = &_extGetName,
        .get_properties = &_extGetProperties,
        .promote = &_extPromote,
        .clone = &_extClone,
        .get_first_stage_view_application_policy = &_extGetFirstStageViewApplicationPolicy,
        .bind_resolved_namespace = &_extBindResolvedNamespace};
    std::unique_ptr<AggStageAstNode> _astNode;
};

/**
 * AggStageParseNode is the base class for implementing the
 * ::MongoExtensionAggStageParseNode interface by an extension.
 *
 * An extension aggregation stage parse node must provide a specialization of this base class and
 * expose it to the host as an ExtensionAggStageParseNodeAdapter.
 */
class AggStageParseNode {
public:
    virtual ~AggStageParseNode() = default;

    std::string_view getName() const {
        return _name;
    }

    virtual BSONObj getQueryShape(const QueryShapeOptsHandle& ctx) const = 0;

    virtual size_t getExpandedSize() const = 0;

    virtual std::vector<VariantNodeHandle> expand() const = 0;

    virtual std::unique_ptr<AggStageParseNode> clone() const = 0;

    virtual BSONObj toBsonForLog() const {
        return BSON(_name << BSONObj());
    }

protected:
    AggStageParseNode() = delete;  // No default constructor.
    explicit AggStageParseNode(std::string_view name) : _name(name) {}

    const std::string _name;
};

/**
 * ExtensionAggStageParseNodeAdapter is a boundary object representation of a
 * ::MongoExtensionAggStageParseNode. It is meant to abstract away the C++ implementation by
 * the extension and provides the interface at the API boundary which will be called upon by the
 * host. The static VTABLE member points to static methods which ensure the correct conversion from
 * C++ context to the C API context.
 *
 * This abstraction is required to ensure we maintain the public
 * ::MongoExtensionAggStageParseNode interface and layout as dictated by the public API.
 * Any polymorphic behavior must be deferred to and implemented by the AggStageParseNode.
 */
class ExtensionAggStageParseNodeAdapter final
    : public CApiAdapter<ExtensionAggStageParseNodeAdapter, ::MongoExtensionAggStageParseNode> {
public:
    MONGO_EXTENSION_ADAPTER_ACTIVE_BASELINE_CAPABILITY_BOUNDS();

    ExtensionAggStageParseNodeAdapter(std::unique_ptr<AggStageParseNode> parseNode)
        : CApiAdapter(&VTABLE), _parseNode(std::move(parseNode)) {
        sdk_tassert(11417107, "Provided AggStageParseNode is null", _parseNode != nullptr);
    }

    ~ExtensionAggStageParseNodeAdapter() = default;

    ExtensionAggStageParseNodeAdapter(const ExtensionAggStageParseNodeAdapter&) = delete;
    ExtensionAggStageParseNodeAdapter& operator=(const ExtensionAggStageParseNodeAdapter&) = delete;
    ExtensionAggStageParseNodeAdapter(ExtensionAggStageParseNodeAdapter&&) = delete;
    ExtensionAggStageParseNodeAdapter& operator=(ExtensionAggStageParseNodeAdapter&&) = delete;

    static ::MongoExtensionAggStageParseNodeVTable getVTable() {
        return VTABLE;
    }

private:
    const AggStageParseNode& getImpl() const noexcept {
        return *_parseNode;
    }

    AggStageParseNode& getImpl() noexcept {
        return *_parseNode;
    }

    static void _extDestroy(::MongoExtensionAggStageParseNode* parseNode) noexcept {
        delete static_cast<ExtensionAggStageParseNodeAdapter*>(parseNode);
    }

    static ::MongoExtensionByteView _extGetName(
        const ::MongoExtensionAggStageParseNode* parseNode) noexcept {
        return stringViewAsByteView(
            static_cast<const ExtensionAggStageParseNodeAdapter*>(parseNode)->getImpl().getName());
    }

    static ::MongoExtensionStatus* _extGetQueryShape(
        const ::MongoExtensionAggStageParseNode* parseNode,
        const ::MongoExtensionHostQueryShapeOpts* ctx,
        ::MongoExtensionByteBuf** queryShape) noexcept {
        return wrapCXXAndConvertExceptionToStatus([&]() {
            *queryShape = nullptr;

            const auto& impl =
                static_cast<const ExtensionAggStageParseNodeAdapter*>(parseNode)->getImpl();

            // Allocate a buffer on the heap. Ownership is transferred to the caller.
            *queryShape =
                new ByteBuf(impl.getQueryShape(makeNegotiatedHandle<QueryShapeOptsHandle>(ctx)));
        });
    };

    /**
     * Expands the provided parse node into one or more AST or parse nodes.
     *
     * The resultant expanded container is allocated by this function. If expansion fails, an error
     * status is returned and no container is allocated.
     *
     * The caller is responsible for freeing any memory used by the extension during `expand()`.
     */
    static ::MongoExtensionStatus* _extExpand(
        const ::MongoExtensionAggStageParseNode* parseNode,
        ::MongoExtensionExpandedArrayContainer** expanded) noexcept;

    static ::MongoExtensionStatus* _extClone(const ::MongoExtensionAggStageParseNode* parseNode,
                                             ::MongoExtensionAggStageParseNode** output) noexcept {
        return wrapCXXAndConvertExceptionToStatus([&]() {
            auto parseNodePtr =
                static_cast<const ExtensionAggStageParseNodeAdapter*>(parseNode)->getImpl().clone();

            *output = new ExtensionAggStageParseNodeAdapter(std::move(parseNodePtr));
        });
    }

    static ::MongoExtensionStatus* _extToBsonForLog(
        const ::MongoExtensionAggStageParseNode* parseNode,
        ::MongoExtensionByteBuf** output) noexcept {
        return wrapCXXAndConvertExceptionToStatus([&]() {
            *output = nullptr;

            const auto& impl =
                static_cast<const ExtensionAggStageParseNodeAdapter*>(parseNode)->getImpl();

            // Allocate a buffer on the heap. Ownership is transferred to the caller.
            *output = new ByteBuf(impl.toBsonForLog());
        });
    }

    /**
     * Expands the provided parse node into one or more AST or parse nodes.
     *
     * The resultant expanded array is allocated by the caller and populated by this function. If
     * populating the expanded array fails for any reason, the expanded array is cleared.
     *
     * The caller is responsible for freeing any memory used by the extension during `expand()`.
     */
    static ::MongoExtensionStatus* _extExpand(const ::MongoExtensionAggStageParseNode* parseNode,
                                              ::MongoExtensionExpandedArray* expanded) noexcept;

    static constexpr ::MongoExtensionAggStageParseNodeVTable VTABLE = {
        .destroy = &_extDestroy,
        .get_name = &_extGetName,
        .get_query_shape = &_extGetQueryShape,
        .expand = &_extExpand,
        .clone = &_extClone,
        .to_bson_for_log = &_extToBsonForLog};
    std::unique_ptr<AggStageParseNode> _parseNode;
};

/**
 * AggStageDescriptor is the base class for implementing the
 * ::MongoExtensionAggStageDescriptor interface by an extension.
 *
 * An extension aggregation stage descriptor must provide a specialization of this base class, and
 * expose it to the host as an ExtensionAggStageDescriptorAdapter.
 */
class AggStageDescriptor {
public:
    virtual ~AggStageDescriptor() = default;

    std::string_view getName() const {
        return std::string_view(_name);
    }

    virtual std::unique_ptr<class AggStageParseNode> parse(BSONObj stageBson) const = 0;

    /**
     * Returns the type of client permitted to specify this stage. Defaults to internal-only so a
     * descriptor that forgets to declare its client type fails closed (rejected from user
     * pipelines) rather than silently becoming user-facing.
     */
    virtual ::MongoExtensionClientType getClientType() const {
        return ::kMongoExtensionClientTypeInternal;
    }

protected:
    AggStageDescriptor() = delete;  // No default constructor.
    explicit AggStageDescriptor(std::string name) : _name(std::move(name)) {}

    const std::string _name;
};

/**
 * ExtensionAggStageDescriptorAdapter is a boundary object representation of a
 * ::MongoExtensionAggStageDescriptor. It is meant to abstract away the C++ implementation
 * by the extension and provides the interface at the API boundary which will be called upon by the
 * host. The static VTABLE member points to static methods which ensure the correct conversion from
 * C++ context to the C API context.
 *
 * This abstraction is required to ensure we maintain the public
 * ::MongoExtensionAggStageDescriptor interface and layout as dictated by the public API.
 * Any polymorphic behavior must be deferred to and implemented by the AggStageDescriptor.
 */
class ExtensionAggStageDescriptorAdapter final
    : public CApiAdapter<ExtensionAggStageDescriptorAdapter, ::MongoExtensionAggStageDescriptor> {
public:
    MONGO_EXTENSION_ADAPTER_ACTIVE_BASELINE_CAPABILITY_BOUNDS();

    ExtensionAggStageDescriptorAdapter(std::unique_ptr<AggStageDescriptor> descriptor)
        : CApiAdapter(&VTABLE), _descriptor(std::move(descriptor)) {
        sdk_tassert(11417108, "Provided AggStageDescriptor is null", _descriptor != nullptr);
    }

    ~ExtensionAggStageDescriptorAdapter() = default;

    ExtensionAggStageDescriptorAdapter(const ExtensionAggStageDescriptorAdapter&) = delete;
    ExtensionAggStageDescriptorAdapter& operator=(const ExtensionAggStageDescriptorAdapter&) =
        delete;
    ExtensionAggStageDescriptorAdapter(ExtensionAggStageDescriptorAdapter&&) = delete;
    ExtensionAggStageDescriptorAdapter& operator=(ExtensionAggStageDescriptorAdapter&&) = delete;

private:
    const AggStageDescriptor& getImpl() const noexcept {
        return *_descriptor;
    }

    AggStageDescriptor& getImpl() noexcept {
        return *_descriptor;
    }

    static ::MongoExtensionByteView _extGetName(
        const ::MongoExtensionAggStageDescriptor* descriptor) noexcept {
        return stringViewAsByteView(
            static_cast<const ExtensionAggStageDescriptorAdapter*>(descriptor)
                ->getImpl()
                .getName());
    }

    static ::MongoExtensionStatus* _extParse(
        const ::MongoExtensionAggStageDescriptor* descriptor,
        ::MongoExtensionByteView stageBson,
        ::MongoExtensionAggStageParseNode** parseNode) noexcept {
        return wrapCXXAndConvertExceptionToStatus([&]() {
            const auto& impl =
                static_cast<const ExtensionAggStageDescriptorAdapter*>(descriptor)->getImpl();
            auto parseNodePtr = impl.parse(bsonObjFromByteView(stageBson));

            sdk_tassert(11217602,
                        (str::stream()
                         << "Descriptor and parse node stage names differ: descriptor='"
                         << std::string(impl.getName()) << "' parseNode='"
                         << std::string(parseNodePtr->getName()) << "'."),
                        impl.getName() == parseNodePtr->getName());

            *parseNode = new ExtensionAggStageParseNodeAdapter(std::move(parseNodePtr));
        });
    }

    static ::MongoExtensionClientType _extGetClientType(
        const ::MongoExtensionAggStageDescriptor* descriptor) noexcept {
        return static_cast<const ExtensionAggStageDescriptorAdapter*>(descriptor)
            ->getImpl()
            .getClientType();
    }

    static constexpr ::MongoExtensionAggStageDescriptorVTable VTABLE = {
        .get_name = &_extGetName,
        .get_client_type = &_extGetClientType,
        .parse = &_extParse,
    };

    std::unique_ptr<AggStageDescriptor> _descriptor;
};

/**
 * ExecAggStage is the base class for implementing the ::MongoExtensionExecAggStage interface by an
 * extension.
 *
 * An extension executable agg stage must provide a specialization of this base class, and
 * expose it to the host as an ExtensionExecAggStageAdapter.
 */
class ExecAggStageBase {
public:
    virtual ~ExecAggStageBase() = default;

    virtual ExtensionGetNextResult getNext(const QueryExecutionContextHandle& execCtx,
                                           ::MongoExtensionExecAggStage* execStage) = 0;

    std::string_view getName() const {
        return _name;
    }

    // Extensions are not required to provide metrics if they do not need to.
    virtual std::unique_ptr<OperationMetricsBase> createMetrics() const {
        return nullptr;
    }

    virtual void setSource(UnownedExecAggStageHandle inputStage) = 0;

    virtual void open() = 0;

    virtual void reopen() = 0;

    virtual void close() = 0;

    virtual BSONObj explain(const QueryExecutionContextHandle& execCtx,
                            ::MongoExtensionExplainVerbosity verbosity) const = 0;

protected:
    ExecAggStageBase(std::string_view name) : _name(name) {}

    virtual UnownedExecAggStageHandle& _getSource() = 0;

    const std::string _name;
};

/**
 * ExecAggStageSource is an execution stage that generates documents. It cannot have a source stage.
 */
class ExecAggStageSource : public ExecAggStageBase {
public:
    void setSource(UnownedExecAggStageHandle inputStage) override {
        sdk_tasserted(10957210, "Calling setSource on a source stage is not supported");
    }

protected:
    ExecAggStageSource(std::string_view name) : ExecAggStageBase(name) {}

    UnownedExecAggStageHandle& _getSource() override {
        sdk_tasserted(10957208, "Calling getSource on a source stage is not supported");
        MONGO_UNREACHABLE;
    }
};

/**
 * Base class for source stages that produce two logical streams: a document-result stream and a
 * metadata-result stream. The advanced() helpers wrap BSON in the envelope expected by the host
 * Exchange: { _streamType: <N>, payload: <doc> }.
 */
class ExecAggStageResultsAndMetadataSource : public ExecAggStageSource {
public:
    /**
     * Identifies which stream a produced document belongs to. Mirrors ::MongoExtensionStreamType
     * from public/api.h.
     */
    enum class StreamType : uint8_t {
        kDocResult = ::MongoExtensionStreamType::kMongoExtensionStreamTypeDocResult,
        kMetaResult = ::MongoExtensionStreamType::kMongoExtensionStreamTypeMetaResult,
    };

    ExtensionGetNextResult advanced(const BSONObj& payload, StreamType streamType) {
        BSONObjBuilder envelopeBob;
        envelopeBob.append("_streamType", static_cast<int>(streamType));
        envelopeBob.append("payload", payload);
        return ExtensionGetNextResult::advanced(makeExtensionBSONObjAsByteBuf(envelopeBob.obj()));
    }

    // Emits an EOS sentinel detected by $_internalStreamTerminator to dispose the Exchange
    // consumer.
    ExtensionGetNextResult advancedMetaStreamEOS() {
        BSONObjBuilder envelopeBob;
        envelopeBob.append("_streamType", static_cast<int>(StreamType::kMetaResult));
        envelopeBob.appendBool("_eos", true);
        return ExtensionGetNextResult::advanced(makeExtensionBSONObjAsByteBuf(envelopeBob.obj()));
    }

    /**
     * Certain stages (e.g. $searchScore) produce per-document metadata that require this overload.
     */
    ExtensionGetNextResult advanced(const BSONObj& payload,
                                    StreamType streamType,
                                    const BSONObj& meta) {
        BSONObjBuilder envelopeBob;
        envelopeBob.append("_streamType", static_cast<int>(streamType));
        envelopeBob.append("payload", payload);
        return ExtensionGetNextResult::advanced(makeExtensionBSONObjAsByteBuf(envelopeBob.obj()),
                                                makeExtensionBSONObjAsByteBuf(meta));
    }

protected:
    ExecAggStageResultsAndMetadataSource(std::string_view name) : ExecAggStageSource(name) {}
};

/**
 * ExecAggStageTransform is an execution stage that operates on documents it receives from a
 * predecessor source stage.  It must be provided with a source stage before getNext() is called.
 */
class ExecAggStageTransform : public ExecAggStageBase {
public:
    void setSource(UnownedExecAggStageHandle inputStage) override {
        _inputStage = std::move(inputStage);
    }

protected:
    ExecAggStageTransform(std::string_view name) : ExecAggStageBase(name), _inputStage(nullptr) {}

    UnownedExecAggStageHandle& _getSource() override {
        sdk_tassert(10957209, "Source stage is invalid", _inputStage.isValid());
        return _inputStage;
    }

private:
    UnownedExecAggStageHandle _inputStage;
};

/**
 * ExecAggStage is a boundary object representation of a
 * ::MongoExtensionExecAggStage. It is meant to abstract away the C++ implementation
 * by the extension and provides the interface at the API boundary which will be called upon by the
 * host. The static VTABLE member points to static methods which ensure the correct conversion from
 * C++ context to the C API context.
 *
 * This abstraction is required to ensure we maintain the public
 * ::MongoExtensionExecAggStage interface and layout as dictated by the public API.
 * Any polymorphic behavior must be deferred to and implemented by the ExecAggStage.
 */
class ExtensionExecAggStageAdapter final
    : public CApiAdapter<ExtensionExecAggStageAdapter, ::MongoExtensionExecAggStage> {
public:
    MONGO_EXTENSION_ADAPTER_ACTIVE_BASELINE_CAPABILITY_BOUNDS();

    ExtensionExecAggStageAdapter(std::unique_ptr<ExecAggStageBase> execAggStage)
        : CApiAdapter(&VTABLE), _execAggStage(std::move(execAggStage)) {
        sdk_tassert(11417109, "Provided ExecAggStageBase is null", _execAggStage != nullptr);
    }

    ~ExtensionExecAggStageAdapter() = default;

    ExtensionExecAggStageAdapter(const ExtensionExecAggStageAdapter&) = delete;
    ExtensionExecAggStageAdapter& operator=(const ExtensionExecAggStageAdapter&) = delete;
    ExtensionExecAggStageAdapter(ExtensionExecAggStageAdapter&&) = delete;
    ExtensionExecAggStageAdapter& operator=(ExtensionExecAggStageAdapter&&) = delete;

    static ::MongoExtensionExecAggStageVTable getVTable() {
        return VTABLE;
    }

private:
    const ExecAggStageBase& getImpl() const noexcept {
        return *_execAggStage;
    }

    ExecAggStageBase& getImpl() noexcept {
        return *_execAggStage;
    }

    static void _extDestroy(::MongoExtensionExecAggStage* execAggStage) noexcept {
        delete static_cast<ExtensionExecAggStageAdapter*>(execAggStage);
    }

    static ::MongoExtensionStatus* _extGetNext(::MongoExtensionExecAggStage* execAggStage,
                                               ::MongoExtensionQueryExecutionContext* execCtxPtr,
                                               ::MongoExtensionGetNextResult* apiResult) noexcept {
        return wrapCXXAndConvertExceptionToStatus([&]() {
            sdk_tassert(11357806, "The api result should be non-null", apiResult != nullptr);
            apiResult->code = ::MongoExtensionGetNextResultCode::kPauseExecution;
            apiResult->resultDocument = createEmptyByteContainer();
            apiResult->resultMetadata = createEmptyByteContainer();

            auto execCtx = makeNegotiatedHandle<QueryExecutionContextHandle>(execCtxPtr);

            auto& impl = static_cast<ExtensionExecAggStageAdapter*>(execAggStage)->getImpl();
            auto extensionResult = impl.getNext(execCtx, execAggStage);
            extensionResult.toApiResult(*apiResult);
        });
    };

    static ::MongoExtensionByteView _extGetName(
        const ::MongoExtensionExecAggStage* execAggStage) noexcept {
        const auto& impl =
            static_cast<const ExtensionExecAggStageAdapter*>(execAggStage)->getImpl();
        return stringViewAsByteView(impl.getName());
    }

    static ::MongoExtensionStatus* _extCreateMetrics(
        const ::MongoExtensionExecAggStage* execAggStage,
        MongoExtensionOperationMetrics** metrics) noexcept {
        return wrapCXXAndConvertExceptionToStatus([&]() {
            const auto& impl =
                static_cast<const ExtensionExecAggStageAdapter*>(execAggStage)->getImpl();
            auto result = impl.createMetrics();

            auto adapter = new OperationMetricsAdapter(std::move(result));
            *metrics = adapter;
        });
    }

    static ::MongoExtensionStatus* _extSetSource(::MongoExtensionExecAggStage* execAggStage,
                                                 ::MongoExtensionExecAggStage* input) noexcept {
        return wrapCXXAndConvertExceptionToStatus([&]() {
            // This method should only ever be called by an extension transform stage (getImpl()
            // should return an ExecAggStageTransform). Source extension stages, by definition,
            // cannot have their source set. Thus, this method should never be called on a source
            // extension stage. If it is, then the tassert in ExecAggStageSource::setSource(...)
            // will be triggered.
            static_cast<ExtensionExecAggStageAdapter*>(execAggStage)
                ->getImpl()
                .setSource(makeNegotiatedHandle<UnownedExecAggStageHandle>(input));
        });
    }

    static ::MongoExtensionStatus* _extOpen(::MongoExtensionExecAggStage* execAggStage) noexcept {
        return wrapCXXAndConvertExceptionToStatus(
            [&]() { static_cast<ExtensionExecAggStageAdapter*>(execAggStage)->getImpl().open(); });
    }

    static ::MongoExtensionStatus* _extReopen(::MongoExtensionExecAggStage* execAggStage) noexcept {
        return wrapCXXAndConvertExceptionToStatus([&]() {
            static_cast<ExtensionExecAggStageAdapter*>(execAggStage)->getImpl().reopen();
        });
    }

    static ::MongoExtensionStatus* _extClose(::MongoExtensionExecAggStage* execAggStage) noexcept {
        return wrapCXXAndConvertExceptionToStatus(
            [&]() { static_cast<ExtensionExecAggStageAdapter*>(execAggStage)->getImpl().close(); });
    }

    static ::MongoExtensionStatus* _extExplain(const ::MongoExtensionExecAggStage* execAggStage,
                                               ::MongoExtensionQueryExecutionContext* execCtxPtr,
                                               ::MongoExtensionExplainVerbosity verbosity,
                                               ::MongoExtensionByteBuf** output) noexcept {
        return wrapCXXAndConvertExceptionToStatus([&]() {
            *output = nullptr;

            const auto& impl =
                static_cast<const ExtensionExecAggStageAdapter*>(execAggStage)->getImpl();

            auto execCtx = makeNegotiatedHandle<QueryExecutionContextHandle>(execCtxPtr);
            // Allocate a buffer on the heap. Ownership is transferred to the caller.
            *output = new ByteBuf(impl.explain(execCtx, verbosity));
        });
    };

    static constexpr ::MongoExtensionExecAggStageVTable VTABLE = {.destroy = &_extDestroy,
                                                                  .get_next = &_extGetNext,
                                                                  .get_name = &_extGetName,
                                                                  .create_metrics =
                                                                      &_extCreateMetrics,
                                                                  .set_source = &_extSetSource,
                                                                  .open = &_extOpen,
                                                                  .reopen = &_extReopen,
                                                                  .close = &_extClose,
                                                                  .explain = &_extExplain};
    std::unique_ptr<ExecAggStageBase> _execAggStage;
};

inline ::MongoExtensionStatus* ExtensionLogicalAggStageAdapter::_extCompile(
    const ::MongoExtensionLogicalAggStage* extLogicalStage,
    ::MongoExtensionExecAggStage** output) noexcept {
    return wrapCXXAndConvertExceptionToStatus([&]() {
        *output = nullptr;

        const auto& impl =
            static_cast<const ExtensionLogicalAggStageAdapter*>(extLogicalStage)->getImpl();

        *output = new ExtensionExecAggStageAdapter(impl.compile());
    });
};

}  // namespace mongo::extension::sdk
