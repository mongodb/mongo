// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once


#include "mongo/db/exec/document_value/value.h"
#include "mongo/db/pipeline/document_source.h"
#include "mongo/db/pipeline/field_path.h"
#include "mongo/db/query/compiler/dependency_analysis/dependencies.h"
#include "mongo/db/query/compiler/dependency_analysis/path_view.h"
#include "mongo/db/query/compiler/dependency_analysis/pipeline_dependency_graph_metrics.h"
#include "mongo/db/query/compiler/type_system/budget.h"
#include "mongo/db/query/compiler/type_system/type.h"
#include "mongo/platform/atomic.h"
#include "mongo/util/modules.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include <boost/optional.hpp>
#include <boost/smart_ptr/intrusive_ptr.hpp>

namespace mongo {
class ExpressionContext;
class NamespaceString;
}  // namespace mongo

namespace mongo::pipeline::dependency_graph {

/**
 * Callback used to query whether a path from the input of the pipeline (i.e. the base collection)
 * may resolve to an array.
 */
using CanPathBeArray = std::function<bool(std::string_view, const NamespaceString&)>;

/**
 * Callback used to query the type of the path inferred from the collection validator.
 */
using GetTypeFromSchema =
    std::function<type_system::Type(std::string_view, const NamespaceString&)>;

/**
 * Always returns true (any path may be an array).
 */
bool defaultCanPathBeArray(std::string_view path, const NamespaceString& nss);

/**
 * Always returns Type::any().
 */
type_system::Type defaultGetTypeFromSchema(std::string_view path, const NamespaceString& nss);

/**
 * Collection metadata accessors used by the dependency graph.
 *
 * 'getTypeFromSchema' returns the validator-derived type for a path. It should be valid for every
 * document in the collection.
 *
 * 'canPathBeArray' returns true when any component of a path may be an array, based on multikey
 * index metadata and the validator-derived type. It must return false whenever
 * 'getTypeFromSchema' returns a type that excludes arrays for the path.
 *
 * This requirement lets the graph call 'canPathBeArray' without also calling 'getTypeFromSchema'
 * when it only needs arrayness information.
 */

struct CollectionMetadataAccessor {
    CollectionMetadataAccessor();
    explicit CollectionMetadataAccessor(CanPathBeArray canPathBeArray);
    CollectionMetadataAccessor(CanPathBeArray canPathBeArray, GetTypeFromSchema getTypeFromSchema);
    /**
     * Constructs an instance which queries metadata from the 'expCtx'.
     */
    explicit CollectionMetadataAccessor(ExpressionContext& expCtx);

    bool canPathBeArray(std::string_view path, const NamespaceString& nss) const;
    type_system::Type getTypeFromSchema(std::string_view path, const NamespaceString& nss) const;
    bool isPipelineTypeInferenceEnabled() const;
    /// Returns zero when type inference is unlimited.
    type_system::CostUnit getPipelineTypeInferenceBudget() const;

private:
    CanPathBeArray _canPathBeArray;
    GetTypeFromSchema _getTypeFromSchema;
    bool _pipelineTypeInferenceEnabled = true;
    type_system::CostUnit _pipelineTypeInferenceBudget = 0;
};

/**
 * Result of looking up which stage last declared or modified a field path.
 */
struct DeclaringStageResult {
    // The sequence of stages that lead to the stage that last declared or modified the field.
    // nullptr if the field originates from the pipeline input (i.e. the base collection or
    // sub-pipeline input).
    std::vector<boost::intrusive_ptr<mongo::DocumentSource>> srcStages;

    // True when the declaring stage was resolved inside a sub-pipeline (e.g. $lookup, $unionWith).
    bool fromSubpipeline = false;
};

/**
 * A "dead" field detected by the aliveness analysis, i.e. a field path that was introduced by a
 * pipeline stage but whose value is never used by any downstream stage and does not appear
 * in the pipeline's final output.
 */
struct DeadField {
    /// The stage which introduced this path.
    boost::intrusive_ptr<mongo::DocumentSource> stage;
    /// The field path that was introduced.
    FieldPath path;
};

/**
 * Classifies where a field path came from, resolved by a single hop (see resolveFieldOrigin).
 */
enum class FieldOriginKind : uint8_t {
    /**
     * The field path passed through unchanged from the pipeline input (the base document).
     * The reported input path is the same as the queried path.
     * Examples:
     * 1. {$project: {a: 1}}
     * 2. {$set: {b: 1}}
     *    > the origin of 'a' is {kBaseDocument, inputField="a"}
     */
    kBaseDocument,
    /**
     * The field path is a value-preserving alias of another path (a "simple" rename). The aliased
     * path is reported. Prefix-aliases are also applied.
     * Examples:
     * 1. {$set: {a: '$b'}}
     *    > The origin of 'a' is {kAlias, inputField="b"}
     *    > The origin of 'a.x' is {kAlias, inputField="b.x"}
     *    > The origin of 'a.x.y' is {kAlias, inputField="b.x.y"}
     * 2. {$set: {a: '$b.c'}} (requires canPathBeArray('b') == false to guard array traversal)
     *    > The origin of 'a' is {kAlias, inputField="b.c"}
     * 3. {$set: {'a.b': '$c'}} (requires canPathBeArray('a') == false to guard reshaping)
     *    > The origin of 'a.b' is {kAlias, inputField="c"}
     * If the requirements are not met, the origin kind is reported as kOther.
     */
    kAlias,
    /**
     * The field path is produced by a sub-pipeline (e.g. a $lookup "as" field). The path from the
     * sub-pipeline is reported.
     * Examples:
     * 1. {$lookup: {as: 'a', pipeline: [{$set: 'b'}]}}, {$unwind: 'a'}
     *    > The origin of 'a.b' is {kSubpipeline, inputField='b'}
     *    > The origin of 'a.b.x' is {kSubpipeline, inputField='b.x'}
     */
    kSubpipeline,
    /**
     * The field path is modified in any other way which prevents further origin resolution.
     * This could be because the path is removed, computed, reshaped, required array traversal of
     * the source path and so on.
     */
    kOther,
};

/**
 * Result of resolving a field path's origin.
 */
struct FieldOrigin {
    /// The kind of operation which produced the path in the query.
    FieldOriginKind kind;
    /// The stage which modified the field. nullptr only for kBaseDocument.
    boost::intrusive_ptr<mongo::DocumentSource> modifyingStage;
    /// The prior path which produced the path in the query. none only for kOther.
    boost::optional<std::string> inputField;
};

/**
 * Represents dependencies between fields and stages in a pipeline. Can be partially rebuilt when
 * the pipeline changes.
 */
class DependencyGraph {
public:
    /**
     * Construct a dependency graph covering the entire container.
     */
    explicit DependencyGraph(const DocumentSourceContainer& container,
                             const NamespaceString& nss,
                             CollectionMetadataAccessor collectionMetadata = {},
                             std::shared_ptr<Metrics> metrics = nullptr);
    /**
     * Construct a dependency graph covering the range [container.begin(), endIt).
     */
    DependencyGraph(const DocumentSourceContainer& container,
                    DocumentSourceContainer::const_iterator endIt,
                    const NamespaceString& nss,
                    CollectionMetadataAccessor collectionMetadata = {},
                    std::shared_ptr<Metrics> metrics = nullptr);
    ~DependencyGraph();
    DependencyGraph(DependencyGraph&&) noexcept;
    DependencyGraph& operator=(DependencyGraph&&) noexcept;

    /**
     * Returns the stage within the pipeline represented by this DependencyGraph instance which last
     * declared, modified or removed the path as seen at the input of 'stage'. If 'stage' is
     * nullptr, returns the stage which last touched the path at the end of the pipeline. Returns
     * nullptr when the path passes through unchanged from the pipeline input.
     *
     * For example, the following stages all modify the path 'a':
     * - {$set: {a: 1}}
     * - {$set: {a.b: 1}}
     * - {$project: {a: 0}}
     * - {$group: {_id: ...}}
     *
     * Note: if this field was last modified by a stage with a sub-pipeline (e.g. $lookup), this
     * does NOT recurse into subpipelines to report which specific subpipeline stage modified this
     * field (if any). If we have a stage like:
     *   {$lookup: {... as: "b", pipeline: [{$set: {x: 12}}]}}
     * querying for field "b.x" after this stage will return the $lookup, NOT the $set.
     */
    boost::intrusive_ptr<mongo::DocumentSource> getPrevModifyingStage(const DocumentSource* stage,
                                                                      PathView path) const;

    /**
     * Like getPrevModifyingStage, but additionally records the chain of intermediate sub-pipeline
     * containing stages that the path crosses through (i.e. in the example above, will return a
     * pointer to $set).
     *
     * When the path crosses into a sub-pipeline (e.g. "docs.x" through a $lookup), the result has
     * 'fromSubpipeline' set to true and 'srcStages' populated with the chain of intermediate
     * sub-pipeline containing stages followed by the final declaring stage (or nullptr if the path
     * comes from the sub-pipeline's input).
     */
    DeclaringStageResult getPrevModifyingStageIncludingSubpipelines_forTest(
        const DocumentSource* stage, PathView path) const;

    /**
     * Returns false if the path as seen at the input of 'stage' can be proven to not be an array.
     * Returns true otherwise. If 'stage' is nullptr, the path is evaluated as it appears at the end
     * of the pipeline.
     */
    bool canPathBeArray(const DocumentSource* stage, PathView path) const;

    /**
     * Returns the constant value of 'path' visible to 'stage' (i.e., as it appears in the input
     * document to 'stage'), if statically known. If 'stage' is nullptr, returns the value visible
     * at the end of the pipeline. Constants are not tracked for fields originating from the
     * pipeline input.
     *
     * A `missing()` Value means the path is provably absent. Returns boost::none when the value is
     * not statically known, which includes the case where resolving the path would have to
     * traverse an array element.
     */
    boost::optional<Value> getConstant(const DocumentSource* stage, PathView path) const;

    /**
     * Returns the type of the path at the input of 'stage'. If 'stage' is nullptr, the path is
     * evaluated as it appears at the end of the pipeline.
     *
     * The type covers the values the path can resolve to under $match, ExpressionFieldPath and
     * Document::getNestedField(). The returned type is not nested, i.e., if it's an object, it will
     * not describe the shape of the object.
     */
    type_system::Type getPathType(const DocumentSource* stage, PathView path) const;

    /**
     * Returns the result of getType(). Only used for testing.
     */
    type_system::Type getType_forTest(const DocumentSource* stage, PathView path) const;

    /**
     * Returns the stages we run type inference on when getType() is called for the given stage and
     * path.
     */
    std::vector<const DocumentSource*> getPossiblyNarrowingStages_forTest(
        const DocumentSource* stage, PathView path) const;

    /**
     * Returns the dependency graph for the sub-pipeline of the given stage (e.g. $lookup,
     * $unionWith), or nullptr if the stage has no sub-pipeline.
     */
    const DependencyGraph* getSubpipelineGraph(const DocumentSource* stage) const;

    /**
     * Returns the field path, visible at the input of 'stage', that is a value-preserving alias of
     * the base-document (collection) field 'baseDocumentPath'. If 'stage' is nullptr, resolves at
     * the end of the pipeline. Returns boost::none when no visible alias exists.
     *
     * Prefix aliases are resolved: querying 'b.x' returns 'a.x' for {$project: {a: '$b'}}.
     * When several aliases reach the queried path, the one that yields the fewest visible path
     * components is returned, breaking ties lexicographically.
     *
     * Examples:
     * 1. {$project: {a: '$b'}}
     *    getBaseDocumentFieldAlias(nullptr, "b") -> "a"
     *    getBaseDocumentFieldAlias(nullptr, "b.x") -> "a.x"
     *    getBaseDocumentFieldAlias(nullptr, "c") -> boost::none (unknown field)
     * 2. {$set: {a: '$b'}}
     *    getBaseDocumentFieldAlias(nullptr, "b") -> "a"
     * 3. {$project: {'p.q': '$a', r: '$a.x', s: '$a.x'}}
     *    getBaseDocumentFieldAlias(nullptr, "a.x") -> "r"
     *    'p.q' resolves to 'p.q.x', which is longer than 'r' and 's', and 'r' wins.
     */
    boost::optional<FieldPath> getBaseDocumentFieldAlias(const DocumentSource* stage,
                                                         PathView baseDocumentPath) const;

    /**
     * Like 'getBaseDocumentFieldAlias', but returns every aliasing path rather than the shortest.
     */
    OrderedPathSet getAllBaseDocumentFieldAliases_forTest(const DocumentSource* stage,
                                                          PathView baseDocumentPath) const;

    /**
     * Resolves 'path', as seen at the input of 'stage', back by a single hop toward its origin.
     * If 'stage' is nullptr, the path is resolved as it appears at the end of the pipeline.
     *
     * See FieldOrigin for more information.
     */
    FieldOrigin resolveFieldOrigin(const DocumentSource* stage, PathView path) const;

    /**
     * Invalidate and recompute the graph from the stage pointed to by 'stageIt' onwards. If
     * 'stageIt' is not given, recomputes the entire graph from the beginning of the container. Only
     * used for testing.
     */
    void recompute_forTest(boost::optional<DocumentSourceContainer::const_iterator> stageIt = {});

    /**
     * Resizes the graph so that it covers the stages in the range [container.begin(), newEndIt).
     * Similarly to std::vector::resize, if the new size is smaller, excess elements are discarded.
     * If the new size is larger, additional elements are initialized. The elements are the stages
     * and their dependency information.
     *
     * 'newEndIt' must be a valid iterator into the underlying container, or the
     * past-the-end iterator. Passing container.begin() resizes the graph to empty.
     * Passing container.end() grows the graph to cover the entire container.
     *
     * This method supports two operations:
     *
     * - Growing - if 'newEndIt' points past the graph's current last stage,
     *   all intermediate stages between the current last stage and the stage preceding
     *   'newEndIt' are read from the container, processed, and appended to the graph.
     *   If the graph is empty, processing starts from the beginning of the container.
     *
     * - Truncating - if 'newEndIt' points to a stage already in the graph (or to
     *   container.begin()), all stages from 'newEndIt' onward are discarded.
     *
     * If the graph already ends just before 'newEndIt', this is a no-op.
     *
     * Important: The caller must ensure that the pipeline stages already represented in the
     * graph have not been modified (e.g. by heuristic rewrites), since they will be retained
     * together with any computed dependency information. If any stage has been modified, first call
     * resize() to truncate the graph back to the last unmodified stage before growing it again with
     * the new stages.
     *
     * Examples:
     *   Suppose the graph currently covers stages [A, B, C] in a container [A, B, C, D, E].
     *
     *   - resize(container.end()) -> grows the graph to [A, B, C, D, E].
     *   - resize(iteratorTo(C)) -> truncates the graph to [A, B].
     *   - resize(iteratorTo(D)) -> no-op, graph already covers [A, B, C].
     *   - resize(container.begin()) -> truncates the graph to empty.
     *
     *   If the graph is empty:
     *   - resize(iteratorTo(D)) -> builds the graph as [A, B, C].
     *
     *   If a rewrite inserts stage X between B and C (container is now [A, B, X, C, D, E]):
     *   - resize(iteratorTo(X)) -> truncates the graph to [A, B], discarding the now-stale C.
     *   - resize(container.end()) -> grows the graph to [A, B, X, C, D, E].
     */
    void resize(DocumentSourceContainer::const_iterator newEndIt);

    /**
     * Returns the set of "dead" fields introduced by single-document transformation stages
     * that are guaranteed to never affect the pipeline output. Deadness is transitive: a field
     * whose only usages are themselves dead is also reported.
     *
     * TODO(SERVER-127212): also walk sub-pipelines and return their dead fields. For now,
     * sub-pipelines are not analyzed; call getSubpipelineGraph(stage)->getDeadFields() to
     * inspect a sub-pipeline.
     */
    std::vector<DeadField> getDeadFields() const;

    /**
     * Returns cumulative metrics shared by this graph and its subpipeline graphs.
     */
    const Metrics& getMetrics() const;

    /// Returns nullptr when type inference is unlimited.
    const type_system::TypeInferenceBudget* getTypeInferenceBudget_forTest() const;

    /**
     * Renders the graph as a string for debug and golden-test output.
     */
    std::string toDebugString() const;

    /**
     * Renders the graph as BSON for debug and golden-test output.
     */
    BSONObj toBSON() const;

    /// Allows tests to suppress debug verification without disabling type inference.
    static Atomic<bool> debugVerifyTypeAndArraynessConsistency_forTest;

private:
    /**
     * Returns the type of the path at the input of 'stage'. If nothing can be said about the type,
     * returns Type::any(). If 'stage' is nullptr, the path is evaluated as it appears at the end of
     * the pipeline.
     *
     * The result is the type of the aggregation expression '$<path>'. This is not necessarily the
     * same type the matcher sees for 'path', since the matcher's array traversal semantics are
     * different in some cases.
     */
    type_system::Type getType(const DocumentSource* stage, PathView path) const;

    class Impl;
    explicit DependencyGraph(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> _impl;
};

/**
 * Owns and lazily constructs the DependencyGraph for a pipeline and allows it to be invalidated and
 * recomputed as the pipeline is rewritten.
 */
class DependencyGraphContext {
public:
    DependencyGraphContext(ExpressionContext& expCtx, DocumentSourceContainer& container);

    /**
     * Returns a dependency graph that covers the stages from the beginning of the container up to
     * and including 'maxStageIt'. If 'maxStageIt' is not given, covers the whole container.
     */
    const DependencyGraph& getGraph(
        boost::optional<DocumentSourceContainer::const_iterator> maxStageIt = {}) const;

    /**
     * Report that the stages starting at 'startIt' may have changed. The graph will be recomputed
     * for those stages on the next call to getGraph().
     */
    void invalidateFrom(DocumentSourceContainer::const_iterator startIt);

private:
    /**
     * Creates a graph instance.
     */
    std::unique_ptr<DependencyGraph> createGraph(
        DocumentSourceContainer::const_iterator endIt) const;

    ExpressionContext& _expCtx;
    DocumentSourceContainer& _container;

    /**
     * The dependency graph is constructed lazily. In order to be able to hide the implementation
     * details of invalidation and recomputation, we declare the field as mutable and initialise and
     * recompute in the getGraph const accessor.
     */
    mutable std::unique_ptr<DependencyGraph> _graph;
};

}  // namespace mongo::pipeline::dependency_graph
