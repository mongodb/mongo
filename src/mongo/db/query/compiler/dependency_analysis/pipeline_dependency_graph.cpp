// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/dependency_analysis/pipeline_dependency_graph.h"

#include "mongo/bson/bson_depth.h"
#include "mongo/bson/bsontypes.h"
#include "mongo/bson/json.h"
#include "mongo/db/exec/document_value/document.h"
#include "mongo/db/exec/document_value/value.h"
#include "mongo/db/pipeline/document_source_lookup.h"
#include "mongo/db/pipeline/document_source_match.h"
#include "mongo/db/pipeline/document_source_single_document_transformation.h"
#include "mongo/db/pipeline/document_source_union_with.h"
#include "mongo/db/pipeline/field_path.h"
#include "mongo/db/pipeline/pipeline.h"
#include "mongo/db/query/compiler/type_system/budget.h"
#include "mongo/db/query/compiler/type_system/expression_typing.h"
#include "mongo/db/query/compiler/type_system/matcher_typing.h"
#include "mongo/db/query/compiler/type_system/transformation_typing.h"
#include "mongo/db/query/query_feature_flags_gen.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/dynamic_bitset.h"
#include "mongo/util/scopeguard.h"
#include "mongo/util/string_map.h"
#include "mongo/util/timer.h"

#include <algorithm>
#include <deque>
#include <limits>
#include <string_view>
#include <utility>
#include <vector>

#include <boost/optional.hpp>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQuery

namespace mongo::pipeline::dependency_graph {

namespace ts = type_system;
namespace {
using Type = ts::Type;

/**
 * Strongly typed alias for int to avoid mixing IDs of different types.
 */
template <typename T>
struct TypedId {
    using ValueType = int32_t;

    static constexpr TypedId none() {
        return TypedId{};
    }

    explicit operator bool() const {
        return *this != none();
    };

    template <typename H>
    friend H AbslHashValue(H h, TypedId id) {
        return H::combine(std::move(h), id.value);
    }

    friend auto operator<=>(const TypedId&, const TypedId&) = default;

    ValueType value{-1};
};

/**
 * NodeContainer stores nodes, when inserting the data structure appends at the end and deals with
 * memory management. Node IDs are unique in the data structure, and are monotonically increasing.
 */
template <typename T>
struct NodeContainer {
    using Id = TypedId<T>;

    T& operator[](Id id) {
        tassert(12503201,
                fmt::format("Invalid access at {}, container size {}", id.value, size()),
                static_cast<size_t>(id.value) < size());
        return _nodes[id.value];
    }

    const T& operator[](Id id) const {
        tassert(12503202,
                fmt::format("Invalid access at {}, container size {}", id.value, size()),
                static_cast<size_t>(id.value) < size());
        return _nodes[id.value];
    }

    bool empty() const {
        return _nodes.empty();
    }

    size_t size() const {
        return _nodes.size();
    }

    T& back() {
        return _nodes.back();
    }

    const T& back() const {
        return _nodes.back();
    }

    void eraseFrom(Id id) {
        _nodes.erase(_nodes.begin() + id.value, _nodes.end());
    }

    Id append(T&& t) {
        Id id = getNextId();
        _nodes.emplace_back(std::move(t));
        return id;
    }

    Id getLastId() const {
        return _nodes.empty() ? Id::none() : Id(_nodes.size() - 1);
    }

    Id getNextId() const {
        return Id(_nodes.size());
    }

    friend bool operator==(const NodeContainer&, const NodeContainer&) = default;

private:
    std::vector<T> _nodes;
};

class StringPool {
public:
    using Id = TypedId<StringPool>;

    Id intern(std::string_view str) {
        auto it = _stringToId.find(str);
        if (it != _stringToId.end()) {
            return it->second;
        }
        Id id(_strings.size());
        _strings.emplace_back(str);
        _stringToId.emplace_hint(it, _strings.back(), id);
        return id;
    }

    Id lookup(std::string_view str) const {
        if (auto it = _stringToId.find(str); it != _stringToId.end()) {
            return it->second;
        }
        return Id::none();
    }

    std::string_view get(Id id) const {
        return _strings.at(id.value);
    }

private:
    std::vector<std::string> _strings;
    StringMap<Id> _stringToId;
};

struct Stage;
struct Scope;
struct Field;

using StageId = TypedId<Stage>;
using ScopeId = TypedId<Scope>;
using FieldId = TypedId<Field>;

using FieldMap = absl::flat_hash_map<StringPool::Id, FieldId>;
using FieldList = boost::container::small_vector<FieldId, 8>;
using ModifiedPrefixPolicy = document_transformation::ModifiedPrefixPolicy;
using ParsedPath = boost::container::small_vector<StringPool::Id, 8>;
using ParsedPathView = std::span<const StringPool::Id>;

/// Describes how a stage exposes its subpipeline's output into the enclosing document.
enum class SubpipelineKind : uint8_t {
    /// The exposure shape is unknown; make no assumptions about where output lands.
    kOther,
    /// Output embedded at a single field (the $lookup "as").
    kEmbedded,
    /// Output merged as whole documents ($unionWith).
    kUnion,
};

/// Metadata describing a stage's subpipeline.
struct SubpipelineInfo {
    std::unique_ptr<DependencyGraph> graph;
    SubpipelineKind kind{SubpipelineKind::kOther};
    /// The path at which the subpipeline output is stored (the $lookup "as"), empty otherwise.
    ParsedPath embeddingPath;
    /// True when we have $unwind({preserveNullAndEmptyArrays: true}) which can make the output
    /// missing, and thus does not preserve the value from the subpipeline (e.g. constant cannot
    /// propagate).
    bool embeddedOutputCanBeMissing{false};
};

/// Represents the set of field definition nodes that a stage or a field definition node depends on.
/// When a stage depends on a field definition, it means that the stage references a field that was
/// most recently modified by that field definition node. Similarly, field definition A can depend
/// on field definition B if A references B through a rename or in an expression.
class FieldDependencies {
public:
    /// Empty field dependencies.
    FieldDependencies() {}

    FieldDependencies(const FieldDependencies&) = default;
    FieldDependencies(FieldDependencies&&) = default;

    FieldDependencies& operator=(const FieldDependencies&) = default;
    FieldDependencies& operator=(FieldDependencies&&) = default;

    /**
     * Checks if the entire document is a dependency (including all fields).
     */
    bool dependsOnWholeDocument() const {
        return _dependsOnWholeDocument;
    }

    auto begin() const {
        tassert(12194201,
                "Called begin() when dependsOnWholeDocument() is true",
                !_dependsOnWholeDocument);
        return _fields.begin();
    }

    auto end() const {
        tassert(12194202,
                "Called end() when dependsOnWholeDocument() is true",
                !_dependsOnWholeDocument);
        return _fields.end();
    }

    /**
     * Adds a dependency on the specified field.
     * Does nothing if the field is already a dependency.
     */
    void insert(FieldId field) {
        if (_dependsOnWholeDocument) {
            // We depend on all fields in this case, including this one.
            return;
        }
        _fields.insert(field);
    }

    /**
     * Makes the entire document a dependency. Individual field dependencies become irrelevant.
     */
    void setDependsOnWholeDocument() {
        _fields.clear();
        _dependsOnWholeDocument = true;
    }

    bool contains(FieldId field) const {
        return _dependsOnWholeDocument || _fields.contains(field);
    }

private:
    absl::flat_hash_set<FieldId> _fields;
    bool _dependsOnWholeDocument{false};
};

/**
 * Stages that need special handling.
 * We amortise the cost of type-checking by setting this once during construction.
 */
enum class StageType : uint8_t {
    kOther,
    kSingleDocumentTransformation,
    kMatch,
};

StageType getStageType(const DocumentSource& documentSource) {
    if (typeid(documentSource) == typeid(DocumentSourceSingleDocumentTransformation)) {
        return StageType::kSingleDocumentTransformation;
    }
    if (typeid(documentSource) == typeid(DocumentSourceMatch)) {
        return StageType::kMatch;
    }
    return StageType::kOther;
}

/**
 * Represents a DocumentSource that references or defines fields (or both).
 */
struct Stage {
    /**
     * Constructs a stage with empty dependencies and no scopes.
     */
    Stage(boost::intrusive_ptr<DocumentSource> documentSource, StageType type)
        : documentSource(std::move(documentSource)), type(type) {}
    boost::intrusive_ptr<DocumentSource> documentSource;
    FieldDependencies dependencies;
    // The scope representing visible definitions immediately _after_ this stage. Stages which
    // do not modify fields just inherit this from the previous stage.
    ScopeId scope;
    // Points to the next new top-level scope. If this stage introduces a new scope, then
    // scope == nextNewScope. Otherwise this either points to a real scope created by some later
    // Stage, or to scopes.end(). Used only for finding the scope to invalidate before rebuilding
    // the graph.
    ScopeId nextNewScope;
    StageType type;
    // If this stage has a subpipeline, points to its metadata; nullptr otherwise.
    SubpipelineInfo* subpipeline = nullptr;
    // Type inference budget used while processing this stage.
    ts::TypeInferenceBudget::Usage typeInferenceUsage;
};

/**
 * Represents the full set of known field definitions that are visible at a specific point in the
 * pipeline.
 *
 * Scopes and Fields together form a trie-like structure. The Scope associated with each stage only
 * contains the visible top-level field definitions, which each point to all visible sub-field
 * definitions and so on.
 *
 * For example, fields and scopes in the pipeline [{$set: {"foo.bar": 1}}, {$set: {"foo.baz": 1}}]
 * would be represented like this:
 *   - fields = {
 *       Field{declaringScope=ScopeId(0), embeddedScope=ScopeId(1)}, // Id 0
 *       Field{declaringScope=ScopeId(1), Metadata=Value(1)},        // Id 1
 *       Field{declaringScope=ScopeId(2), embeddedScope=ScopeId(3)}, // Id 2
 *       Field{declaringScope=ScopeId(3), Metadata=Value(1)},        // Id 3
 *     }
 *   - scopes = {
 *       Scope{fields={"foo": FieldId(0)}, stage=StageId(0)},  // Id 0
 *       Scope{fields={"bar": FieldId(1)}, stage=StageId(0)},  // Id 1
 *       Scope{fields={"foo": FieldId(2)}, stage=StageId(1)},  // Id 2
 *       // Note that "bar" is not redefined here, so this scope points to the original definition.
 *       Scope{fields={"bar": FieldId(1), "baz": FieldId(3)}, stage=StageId(1)},  // Id 3
 *     }
 */
struct Scope {
    Scope(StageId stage, ScopeId exhaustiveScope, FieldId missingField, FieldMap fields = {})
        : fields(std::move(fields)),
          stage(stage),
          exhaustiveScope(exhaustiveScope),
          missingField(missingField) {}

    // Set of fields visible in this scope.
    FieldMap fields;
    // Declaring stage.
    StageId stage;
    // If valid, points to the scope which is considered to have modified any unknown fields.
    // For a {$group} followed by {$set}, the $group scope has exhaustiveScope = $group.scope
    // (self), the $set scope has exhaustiveScope = $group.scope also, since any field not known
    // to $set is considered modified by $group. If we do not have an exhaustiveScope, the field
    // can be assumed to come from the document.
    ScopeId exhaustiveScope;
    // Sentinel FieldId for any field made "missing" by this stage.
    // This is also the minimum FieldId declared by this stage.
    FieldId missingField;
};

/**
 * Holds arrayness information or a constant value (if known).
 *
 * FieldMetadata is stored within every Field node in the graph. Since Field nodes are pretty
 * numerous, we try to keep the size of this struct as small as possible.
 */
struct FieldMetadata {
    bool isDefault() const {
        return *this == FieldMetadata{};
    }

    bool operator==(const FieldMetadata&) const = default;

    /**
     * True if the value of this field can be type array.
     */
    bool canFieldBeArray : 1 {true};

    /**
     * True if the value of this field is known to be the BSON missing value. I.e., the field is
     * guaranteed to be absent.
     */
    bool knownToBeMissing : 1 {false};

    /**
     * True if a constant value for this field is statically known. The actual Value is stored in
     * `Impl::_constants` keyed by the field's FieldId. This bit is an optimization to skip the
     * side-table lookup when no constant is tracked. Invariant: 'hasConstant' is true iff the
     * field's FieldId is in `_constants` (asserted in 'getConstantForField()').
     */
    bool hasConstant : 1 {false};
};

// It's fine to change the assert and increase the size of the FieldMetadata, but there should be a
// good reason to do so, since the knock-on effect is large (many fields in a graph). If you managed
// to reduce it - thanks! :)
static_assert(sizeof(FieldMetadata) == 1, "FieldMetadata size has changed");

/**
 * Represents a definition of a single path component. Each redefinition of a field is represented
 * as a separate node.
 *
 * Since Field nodes are pretty numerous, we try to keep the size of this struct as small as
 * possible.
 */
struct Field {
    Field(ScopeId declaringScope,
          ScopeId embeddedScope = ScopeId::none(),
          FieldMetadata metadata = {})
        : declaringScope(declaringScope), embeddedScope(embeddedScope), metadata(metadata) {}

    // Note: Field order is dictated by type alignment as opposed to semantics, to reduce
    // padding and the overall size of the structure.

    FieldDependencies dependencies{};
    // Scope declaring this field.
    // NOTE: We might not need to track this, since we know the scope in lookupField.
    ScopeId declaringScope{ScopeId::none()};
    // Embedded scope containing nested fields (e.g. 'a.b').
    ScopeId embeddedScope{ScopeId::none()};
    // This could also be stored as a node, and referenced here by its ID.
    FieldMetadata metadata{};
};

// It's fine to change the assert and increase the size of a Field, but there should be a good
// reason to do so, since the knock-on effect is large (many fields in a graph). If you managed to
// reduce it - thanks! :)
// The Abseil flat_hash_set seems to change size under a sanitized build. Itis easier to ignore it
// and check the remaining overheads.
static_assert(sizeof(Field) - sizeof(FieldDependencies) == 16, "Field size has changed");

// Information extracted from DocumentSource to populate the graph.
class DocumentSourceInfo {
public:
    explicit DocumentSourceInfo(const DocumentSource& documentSource)
        : _documentSource(documentSource), _type(getStageType(documentSource)) {
        if (documentSource.getDependencies(&_deps) == DepsTracker::State::NOT_SUPPORTED) {
            _deps.needWholeDocument = true;
        }
    }

    void describeTransformation(document_transformation::DocumentOperationVisitor& visitor) const {
        _documentSource.describeTransformation(visitor);
    }

    bool dependsOnWholeDocument() const {
        return _deps.needWholeDocument;
    }

    const OrderedPathSet& getPathDependencies() const {
        return _deps.fields;
    }

    bool isSingleDocumentTransformation() const {
        return _type == StageType::kSingleDocumentTransformation;
    }

    StageType getType() const {
        return _type;
    }

private:
    const DocumentSource& _documentSource;
    // Dependencies.
    DepsTracker _deps;
    StageType _type;
};

static_assert(document_transformation::DescribesDocumentTransformation<DocumentSourceInfo>);

void updateMetadataForMissingValue(FieldMetadata& metadata) {
    metadata.canFieldBeArray = false;
    metadata.knownToBeMissing = true;
    metadata.hasConstant = false;
}

void updateMetadataForConstant(FieldMetadata& metadata, const Value& value) {
    metadata.hasConstant = true;
    metadata.canFieldBeArray = value.isArray();
    metadata.knownToBeMissing = false;
}

void updateMetadataForType(FieldMetadata& metadata, const Type& type) {
    metadata.canFieldBeArray = type.hasType(BSONType::array);
}


/// Result type used when looking up a field.
enum class FieldMatchType : uint8_t {
    /**
     * We found the exact field node matching the requested path.
     * Example: lookup was for x.y.z and we found x.y.z.
     */
    kExact,
    /**
     * We found a field node with no embedded scope which shadowed the requested path.
     * Example: lookup was for x.y.z, but we found x.y and there is no embedded scope. We return x.y
     * and consider it as shadowing x.y.z
     */
    kShadowed,
    /**
     * We did not find a matching field node, but we know that it could originate at the scope
     * whose <missing> field we return. The <missing> field's metadata indicates whether the field
     * is truly absent (knownToBeMissing=true, e.g. after inclusion projection) or merely unknown
     * (knownToBeMissing=false, e.g. after $replaceRoot with an expression).
     */
    kMissing,
    /**
     * We did not find a matching field node, and *we are certain* that the result of the path
     * expression is unchanged by the pipeline, and is the same as when evaluated against the base
     * document.
     * Example: lookup was for x.y.z, and the scope inherits the base document fields
     * (non-exhaustive), but it does not provide an in-graph definition for 'x', and there is no
     * scope which could modify 'x' implicitly, therefore, it comes from the collection.
     * Note that this is the type that should be used for any match holding a base document field
     * reference, even if it would otherwise be an exact match due to an inclusion projection.
     * Example:
     * {$project: {x: 1}} and x comes from the base document, a lookup for x will return
     * kBaseDocument instead of kExact.
     */
    kBaseDocument,
};

/**
 * Result from field lookup.
 */
struct FieldMatch {
    static FieldMatch exact(FieldId fieldId) {
        tassert(12266801, "Invalid field ID in kExact match", fieldId);
        return {fieldId, FieldMatchType::kExact};
    }

    static FieldMatch shadowed(FieldId fieldId) {
        tassert(12266802, "Invalid field ID in kShadowed match", fieldId);
        return {fieldId, FieldMatchType::kShadowed};
    }

    static FieldMatch missing(FieldId fieldId) {
        tassert(12266803, "Invalid field ID in kMissing match", fieldId);
        return {fieldId, FieldMatchType::kMissing};
    }

    static FieldMatch baseDocument() {
        return {FieldId::none(), FieldMatchType::kBaseDocument};
    }

    FieldId fieldId;
    FieldMatchType type;
};

/// Result from looking up a full path. Unlike FieldMatch, it also represents the full looked up
/// path, including the prefix before the matched field. For example, if we are looking up the field
/// "a.b.c.d" and only "a.b" is defined, "a" is the prefix, 'b' is the matched field and 'c.d' is
/// the suffix.
struct PathMatch {
    FieldId baseField() const {
        return prefix.empty() ? field.fieldId : prefix.front();
    }

    PathView suffix() const {
        auto suffix = path.tail(prefix.size() + 1);
        tassert(13764302, "Only shadowed matches have a suffix", suffix);
        return *suffix;
    }

    ParsedPathView parsedSuffix() const {
        return ParsedPathView(parsedPath).subspan(prefix.size() + 1);
    }

    /// The full path. Not owned here.
    PathView path;
    /// The full parsed path. Owned here.
    ParsedPath parsedPath;
    /// The stage that last defined matching field.
    StageId stageId;
    FieldMatch field;
    FieldList prefix = {};
};

}  // namespace

Atomic<bool> DependencyGraph::debugVerifyTypeAndArraynessConsistency_forTest{true};

bool defaultCanPathBeArray(std::string_view path, const NamespaceString& nss) {
    return true;
}

ts::Type defaultGetTypeFromSchema(std::string_view, const NamespaceString& nss) {
    return ts::Type::any();
}

namespace {
/// Wrapper for the PathArrayness API passed into the graph as CanPathBeArray.
struct CanPathBeArrayForNss {
    bool operator()(std::string_view path, const NamespaceString& nss) const {
        auto fieldPath = fieldPathWithValidationStatus(std::string(path));
        return !fieldPath.isOK() || expCtx.canPathBeArrayForNss(fieldPath.getValue(), nss);
    }
    ExpressionContext& expCtx;
};

struct GetTypeFromSchemaForNss {
    ts::Type operator()(std::string_view path, const NamespaceString& nss) const {
        return expCtx.getTypeFromSchemaForNss(path, nss);
    }
    ExpressionContext& expCtx;
};
}  // namespace

CollectionMetadataAccessor::CollectionMetadataAccessor()
    : CollectionMetadataAccessor(defaultCanPathBeArray, defaultGetTypeFromSchema) {}

CollectionMetadataAccessor::CollectionMetadataAccessor(CanPathBeArray canPathBeArray)
    : CollectionMetadataAccessor(std::move(canPathBeArray), defaultGetTypeFromSchema) {}

CollectionMetadataAccessor::CollectionMetadataAccessor(CanPathBeArray canPathBeArray,
                                                       GetTypeFromSchema getTypeFromSchema)
    : _canPathBeArray(std::move(canPathBeArray)),
      _getTypeFromSchema(std::move(getTypeFromSchema)) {}

CollectionMetadataAccessor::CollectionMetadataAccessor(ExpressionContext& expCtx)
    : CollectionMetadataAccessor(CanPathBeArrayForNss{expCtx}, GetTypeFromSchemaForNss{expCtx}) {
    _pipelineTypeInferenceEnabled =
        expCtx.getQueryKnobConfiguration().getEnablePipelineTypeInference();
    _pipelineTypeInferenceBudget =
        expCtx.getQueryKnobConfiguration().getPipelineTypeInferenceBudget();
}

bool CollectionMetadataAccessor::canPathBeArray(std::string_view path,
                                                const NamespaceString& nss) const {
    return _canPathBeArray(path, nss);
}

ts::Type CollectionMetadataAccessor::getTypeFromSchema(std::string_view path,
                                                       const NamespaceString& nss) const {
    return _getTypeFromSchema(path, nss);
}

bool CollectionMetadataAccessor::isPipelineTypeInferenceEnabled() const {
    return _pipelineTypeInferenceEnabled;
}

ts::CostUnit CollectionMetadataAccessor::getPipelineTypeInferenceBudget() const {
    return _pipelineTypeInferenceBudget;
}

namespace {
/// RAII helper that appends a dotted path component to 'buf' on construction and restores
/// 'buf' to its prior length on destruction. Modeled after FieldRef::FieldRefTempAppend.
class ScopedPathComponent {
public:
    ScopedPathComponent(std::string& buf, std::string_view component)
        : _buf(buf), _prevLen(buf.size()) {
        if (!_buf.empty()) {
            _buf.push_back('.');
        }
        _buf.append(component.data(), component.size());
    }

    ~ScopedPathComponent() {
        _buf.resize(_prevLen);
    }

private:
    std::string& _buf;
    size_t _prevLen;
};
}  // namespace

namespace {
/// Returns whether 'path' would pass FieldPath validation.
/// TODO(SERVER-140403): Remove this.
bool isValidFieldPath(PathView path) {
    if (path.fullPath().empty()) {
        return false;
    }
    size_t numComponents = 0;
    for (std::string_view component : path.components()) {
        if (++numComponents > BSONDepth::getMaxAllowableDepth()) {
            return false;
        }
        if (!FieldPath::validateFieldName(component).isOK()) {
            return false;
        }
    }
    return true;
}

/// Returns the type of the given path in a value of the given type, when traversed following the
/// semantics of an ExpressionFieldPath. If the given path is not a valid FieldPath, returns `any`.
Type resolvePathType(Type type, PathView path) {
    if (!isValidFieldPath(path)) {
        return Type::any();
    }
    return ts::expression::traversePath(
        std::move(type), path, ts::expression::PathSemantics::kFieldPath);
}

/// Returns the type of a non-array value which holds no array along the dotted 'path' below it.
Type nonArrayPathType(boost::optional<PathView> path) {
    Type type = ts::complementOf(Type(BSONType::array, ts::Extent::kAll));
    if (path) {
        type.setField(path->front(), nonArrayPathType(path->tail()));
    }
    return type;
}

/**
 * Returns the type of the field at the given path, ignoring array alternatives on the prefix.
 * This means an array on the non-leaf components will not contribute a type. However, a scalar will
 * contribute 'missing'.
 * - {a: {b: number}}, path 'a.b' -> number
 * - {a: {b: number}|array}, path 'a.b' -> number
 * - {a: {b: number}|number}, path 'a.b' -> number|missing
 *
 * We want this in one specific case and that is splicing together the prefix from the graph and the
 * type from the collection. Specifically, when we have a path that aliases a path in the
 * collection, but under a potentially modified prefix, the graph will already know the correct type
 * and possibly narrower type for the modified prefix.
 * - {$project: {a.b: '$c'}}
 *   The project will drop 'a' if it is scalar. It will reshape 'a', if it is an array, to contain
 *   objects with {b: "$c"}.
 * - {$project: {a.b: 1}}, and schema={a: {b: number}|number}
 *   The project will drop 'a', if it is the scalar case.
 *   But the graph might know (through type inference) that 'a' is non-number,
 *   so we should access via the graph's knowledge of 'a' instead of the schema.
 */
Type getFieldAtPath(Type type, PathView path) {
    const Type scalars = Type::anyScalar();
    for (std::string_view component : path.components()) {
        if (!type.hasType(BSONType::object)) {
            return Type::missing();
        }
        const bool hasScalar = !intersectionOf(type, scalars).isNever();
        type = type.getField(component);
        if (hasScalar) {
            type = unionOf(std::move(type), Type::missing());
        }
    }
    return type;
}

/**
 * Returns the possible BSON types at the path for the effective narrowing metrics.
 * Omitting object shapes avoids expensive object comparisons and copy-on-write of their field maps.
 */
auto getTypeForNarrowingCheck(Type type, PathView path) {
    // We have no implied semantics, but field-path semantics are convenient because they retain
    // prefix arrays and leaf types.
    using namespace ts::expression;
    auto field = traversePath(std::move(type), path, PathSemantics::kFieldPath);
    field.clearFields();
    return field;
}

}  // namespace

class DependencyGraph::Impl {
public:
    explicit Impl(const DocumentSourceContainer& container,
                  DocumentSourceContainer::const_iterator endIt,
                  const NamespaceString& nss,
                  CollectionMetadataAccessor collectionMetadata,
                  std::shared_ptr<Metrics> metrics,
                  std::shared_ptr<ts::TypeInferenceBudget> budget = nullptr)
        : _container(container),
          _mainNss(nss),
          _collectionMetadata(std::move(collectionMetadata)),
          _metrics(metrics ? std::move(metrics) : std::make_shared<Metrics>()),
          _budget(std::move(budget)) {
        if (auto limit = _collectionMetadata.getPipelineTypeInferenceBudget();
            limit > 0 && !_budget) {
            // The budget is shared by all pipelines in the query.
            _budget = std::make_shared<ts::TypeInferenceBudget>(limit);
        }
        grow(endIt);
    }

    const Metrics& getMetrics() const {
        return *_metrics;
    }

    const ts::TypeInferenceBudget* getTypeInferenceBudget() const {
        return _budget.get();
    }

    boost::intrusive_ptr<mongo::DocumentSource> getPrevModifyingStage(const DocumentSource* ds,
                                                                      PathView path) const {
        return getPrevModifyingStage(lookupPath(ds, path));
    }

    DeclaringStageResult getPrevModifyingStageIncludingSubpipelines(const DocumentSource* ds,
                                                                    PathView path) const {
        auto match = lookupPath(ds, path);
        // If the field is shadowed by a stage with a sub-pipeline (e.g. $lookup),
        // resolve the remaining suffix path against the sub-pipeline's graph.
        if (match.field.type == FieldMatchType::kShadowed) {
            ScopeId declaringScopeId = _fields[match.field.fieldId].declaringScope;
            StageId declaringStageId = _scopes[declaringScopeId].stage;
            if (auto* subGraph = getSubpipelineForPath(declaringStageId, match.parsedPath)) {
                auto result = subGraph->getPrevModifyingStageIncludingSubpipelines_forTest(
                    nullptr, match.suffix());
                result.srcStages.insert(result.srcStages.begin(),
                                        _stages[declaringStageId].documentSource);
                result.fromSubpipeline = true;
                return result;
            }
        }

        return {{getPrevModifyingStage(match)}};
    }

    bool canPathBeArray(const DocumentSource* ds, PathView path) const {
        const auto match = lookupPath(ds, path);
        if constexpr (kDebugBuild) {
            verifyTypeAndArraynessConsistency(match);
        }
        return canPathBeArray(match);
    }

    boost::optional<Value> getConstant(const DocumentSource* ds, PathView path) const {
        auto match = lookupPath(ds, path);
        const auto [fieldId, type] = match.field;

        // An array anywhere in the prefix means the path may not resolve to a single value.
        if (canPrefixContainArrays(match.prefix)) {
            return boost::none;
        }

        switch (type) {
            case FieldMatchType::kExact:
                if (auto c = getConstantForField(fieldId)) {
                    return c;
                }
                if (_fields[fieldId].metadata.knownToBeMissing) {
                    return Value();
                }
                return boost::none;
            case FieldMatchType::kShadowed:
                if (auto c = getConstantForField(fieldId)) {
                    return walkConstant(*std::move(c), match.parsedSuffix());
                }
                if (auto* subGraph = getSubpipelineForValuePreservingPath(match)) {
                    return subGraph->getConstant(nullptr, match.suffix());
                }
                return boost::none;
            case FieldMatchType::kMissing:
                if (_fields[fieldId].metadata.knownToBeMissing) {
                    return Value();
                }
                return boost::none;
            case FieldMatchType::kBaseDocument:
                return boost::none;
        }

        MONGO_UNREACHABLE_TASSERT(11939201);
    }

    Type getTypeFromSchema(std::string_view path) const {
        auto type = _collectionMetadata.getTypeFromSchema(path, _mainNss);
        LOGV2_DEBUG(13907005,
                    5,
                    "Querying collection schema type",
                    "ns"_attr = _mainNss,
                    "path"_attr = path,
                    "pathType"_attr = type.toDebugString());
        return type;
    }

    /**
     * Fallback when the type inference feature flag is disabled.
     * By returning a non-array type, we ensure that we do not break callers which may have migrated
     * to the Type-based API, but only care about arrayness, which we can report without type
     * inference.
     */
    Type getTypeFallback(PathMatch match) const {
        if (!canPathBeArray(match)) {
            return complementOf(Type::anyArray());
        }
        return Type::any();
    }

    /// Evaluates the type as if by ExpressionFieldPath. Used for testing.
    Type getType(const DocumentSource* ds, PathView path) const {
        const auto match = lookupPath(ds, path);
        if (!feature_flags::gFeatureFlagQueryTypeInference.checkEnabled()) {
            return getTypeFallback(match);
        }
        if constexpr (kDebugBuild) {
            verifyTypeAndArraynessConsistency(match);
        }
        return getType(match);
    }

    Type getPathType(const DocumentSource* ds, PathView path) const {
        const auto match = lookupPath(ds, path);
        if (!feature_flags::gFeatureFlagQueryTypeInference.checkEnabled()) {
            return getTypeFallback(match);
        }
        if constexpr (kDebugBuild) {
            verifyTypeAndArraynessConsistency(match);
        }
        return getPathType(match);
    }

    Type getPathType(const PathMatch& pathMatch, bool arraynessOnly = false) const {
        // Empty path components (e.g. "a..b") are not supported in ExpressionFieldPath.
        // They are supported in match expressions but we need to return a type that's correct under
        // all path semantics.
        if (!isValidFieldPath(pathMatch.path)) {
            return Type::any();
        }
        Type docType = getDocumentType(pathMatch, arraynessOnly);
        Type pathType = ts::getPathType(docType, pathMatch.path);
        pathType.clearFields();
        LOGV2_DEBUG(13907001,
                    5,
                    "Returning type for path",
                    "ns"_attr = _mainNss,
                    "path"_attr = pathMatch.path.fullPath(),
                    "origin"_attr = formatPathOrigin(pathMatch),
                    "pathType"_attr = pathType.toDebugString());
        return pathType;
    }

    /**
     * Invokes the callback on each stage that might help us narrow the type of 'path' that is
     * visible to 'ds'. The callback may return false to indicate that we should exit early, for
     * example because the type was already narrowed to 'never'.
     */
    template <std::predicate<const DocumentSourceMatch&, StageId> Callback>
    void forEachPossiblyNarrowingStage(const DocumentSource* ds,
                                       PathView path,
                                       const Callback& cb) const {
        forEachPossiblyNarrowingStage(lookupPath(ds, path), cb);
    }

    template <std::predicate<const DocumentSourceMatch&, StageId> Callback>
    void forEachPossiblyNarrowingStage(const PathMatch& pathMatch, const Callback& cb) const {
        // We need to determine the range of relevant stages. Any $match within this range may allow
        // us to constrain the set of possible types.
        //
        // The end of the range is the stage right before the current stage.
        const StageId end = pathMatch.stageId;
        if (!end) {
            return;
        }

        // The start of the range is the stage right after the stage that last modified the given
        // path.
        const StageId start = [&]() {
            const FieldId topLevelFieldId = pathMatch.baseField();
            if (!topLevelFieldId) {
                return StageId{0};
            }
            ScopeId declaringScope = _fields[topLevelFieldId].declaringScope;
            return StageId{_scopes[declaringScope].stage.value + 1};
        }();

        // We skip any stage that doesn't depend on the given path.
        const auto dependsOnPath = [&](const Stage& stage) {
            for (auto&& field : pathMatch.prefix) {
                if (stage.dependencies.contains(field)) {
                    return true;
                }
            }
            const FieldId leaf = pathMatch.field.fieldId;
            return stage.dependencies.contains(leaf);
        };

        for (StageId stageId = start; stageId <= end; stageId.value++) {
            const Stage& stage = _stages[stageId];
            if (stage.type == StageType::kMatch) {
                const auto& match = checked_cast<const DocumentSourceMatch&>(*stage.documentSource);
                if (dependsOnPath(stage) && !cb(match, stageId)) {
                    return;
                }
            }
        }
    }

    const DependencyGraph* getSubpipelineGraph(const DocumentSource* ds) const {
        auto stageId = getStageId(ds);
        auto* sub = _stages[stageId].subpipeline;
        return sub ? sub->graph.get() : nullptr;
    }

    /**
     * Returns the subpipeline graph that 'path' resolves into, or nullptr if it does not. 'path'
     * resolves into 'stageId's subpipeline when the stage's embedding path is a prefix of it (the
     * embedding field itself, or any field nested under it).
     */
    const DependencyGraph* getSubpipelineForPath(StageId stageId, ParsedPathView path) const {
        const auto* sub = _stages[stageId].subpipeline;
        if (!sub || sub->kind != SubpipelineKind::kEmbedded) {
            return nullptr;
        }
        const auto& embedding = sub->embeddingPath;
        if (path.size() < embedding.size()) {
            return nullptr;
        }
        if (!std::equal(embedding.begin(), embedding.end(), path.begin())) {
            return nullptr;
        }
        return sub->graph.get();
    }

    /**
     * Returns the subpipeline graph when resolving the suffix preserves the value of the full path.
     *
     * Unlike getSubpipelineForPath(), returns nullptr when a prefix can traverse an array.
     * The output parameter 'canBeMissing' is set to true if the path can be missing like with
     * preserveNullAndEmptyArrays.
     */
    const DependencyGraph* getSubpipelineForValuePreservingPath(const PathMatch& match,
                                                                bool& canBeMissing) const {
        canBeMissing = false;
        if (match.field.type != FieldMatchType::kShadowed) {
            return nullptr;
        }

        const auto fieldId = match.field.fieldId;
        if (canPrefixContainArrays(match.prefix) || _fields[fieldId].metadata.canFieldBeArray) {
            return nullptr;
        }

        const ScopeId declaringScopeId = _fields[fieldId].declaringScope;
        const StageId declaringStageId = _scopes[declaringScopeId].stage;
        const auto* subpipeline = _stages[declaringStageId].subpipeline;
        if (!subpipeline) {
            return nullptr;
        }

        const auto* graph = getSubpipelineForPath(declaringStageId, match.parsedPath);
        canBeMissing = graph && subpipeline->embeddedOutputCanBeMissing;
        return graph;
    }

    /**
     * Returns the subpipeline graph when resolving the suffix preserves the value of the full path.
     *
     * Unlike getSubpipelineForPath(), returns nullptr when a prefix can traverse an array or an
     * embedding can be missing from the enclosing document.
     */
    const DependencyGraph* getSubpipelineForValuePreservingPath(const PathMatch& match) const {
        bool canBeMissing = false;
        const auto* graph = getSubpipelineForValuePreservingPath(match, canBeMissing);
        return canBeMissing ? nullptr : graph;
    }

    FieldOrigin resolveFieldOrigin(const DocumentSource* ds, PathView path) const {
        auto match = lookupPath(ds, path);
        const auto& prefix = match.prefix;
        const auto [fieldId, type] = match.field;

        if (type == FieldMatchType::kBaseDocument) {
            return {FieldOriginKind::kBaseDocument, nullptr, std::string(path.fullPath())};
        }

        StageId declaringStageId = _scopes[_fields[fieldId].declaringScope].stage;
        const auto& declaringStage = _stages[declaringStageId].documentSource;

        // If the prefix of the path in question could contain arrays, we stop resolution, since
        // that could require array traversal.
        if (canPrefixContainArrays(prefix)) {
            return {FieldOriginKind::kOther, declaringStage, boost::none};
        }

        // Helper to check if the prefix can be array. Used when resolving {$set: {a: '$b.c'}}
        // we want to ensure 'b' is non-array (array traversal).
        auto canPrefixRequireArrayTraversal = [&](PathView path) {
            if (auto prefix = path.removeLast()) {
                return canPathBeArray(declaringStage.get(), *prefix);
            }
            return false;
        };

        switch (type) {
            case FieldMatchType::kExact: {
                // Exact match means we just need to check if there is no array-traversal.
                if (auto* oldPath = getRenameOldPath(fieldId);
                    oldPath && !canPrefixRequireArrayTraversal(*oldPath)) {
                    return {FieldOriginKind::kAlias, declaringStage, *oldPath};
                }
                return {FieldOriginKind::kOther, declaringStage, boost::none};
            }
            case FieldMatchType::kShadowed: {
                // Several cases to handle when shadowed.

                // If the path comes from a $lookup, we need to ensure that the $lookup 'as' field
                // was unwound.
                if (auto* subGraph = getSubpipelineForPath(declaringStageId, match.parsedPath);
                    subGraph && !_fields[fieldId].metadata.canFieldBeArray) {
                    // Strip the embedding field path (shadowing portion).
                    return {FieldOriginKind::kSubpipeline,
                            declaringStage,
                            std::string(match.suffix().fullPath())};
                }

                // The path prefix is a rename. We need to check if it's aliasing and that the full
                // path is array-free on the prefix.
                if (auto* oldPath = getRenameOldPath(fieldId);
                    oldPath && !canPrefixRequireArrayTraversal(*oldPath)) {
                    auto aliasedPath = fmt::format("{}.{}", *oldPath, match.suffix().fullPath());
                    return {FieldOriginKind::kAlias, declaringStage, aliasedPath};
                }
                return {FieldOriginKind::kOther, declaringStage, boost::none};
            }
            case FieldMatchType::kMissing: {
                return {FieldOriginKind::kOther, declaringStage, boost::none};
            }
            case FieldMatchType::kBaseDocument:
                MONGO_UNREACHABLE_TASSERT(13052601);
        }
        MONGO_UNREACHABLE_TASSERT(13052602);
    }

    /**
     * If the old path of the rename for the given field is a base document field, returns whether
     * that field can be an array. Returns true in all other cases.
     */
    bool canRenamePrefixBeArray(FieldId fieldId) const {
        const auto* oldPath = getRenameOldPath(fieldId);
        if (!oldPath) {
            // Not a rename.
            return true;
        }

        const auto* ds = getDeclaringDocumentSource(_fields[fieldId].declaringScope);
        if (getPrevModifyingStage(ds, *oldPath)) {
            // The old path is not a base document field.
            return true;
        }

        auto prefix = PathView(*oldPath).removeLast();
        return prefix && canPathBeArray(ds, *prefix);
    }

    /**
     * Invokes the callback for every path visible in 'scopeId' that is an alias for the base
     * document path 'docPath'.
     */
    template <typename Callback>
    void forEachBaseDocumentFieldAlias(ScopeId scopeId,
                                       PathView docPath,
                                       const Callback& cb) const {
        auto parsedDocPath = parsePath(docPath);
        forEachFieldBreadthFirst(
            scopeId, [&](FieldId fieldId, const FieldList& prefix, const ParsedPath& fieldPath) {
                if (canPrefixContainArrays(prefix)) {
                    // Reject array traversal. Any subpath will be ineligible too.
                    return FieldVisit::kPrune;
                }
                auto* alias = getCollectionAlias(fieldId);
                // Filter for aliases of the base document field or alias prefixes.
                if (!alias || alias->size() > parsedDocPath.size() ||
                    !std::equal(alias->begin(), alias->end(), parsedDocPath.begin())) {
                    return FieldVisit::kContinue;
                }
                // An array in the rename source prefix means array traversal - bail out.
                if (canCollectionFieldPrefixBeArray(*alias) && canRenamePrefixBeArray(fieldId)) {
                    return FieldVisit::kContinue;
                }
                cb(buildDottedPath(fieldPath, docPath.tail(alias->size())));
                return FieldVisit::kContinue;
            });
    }

    boost::optional<FieldPath> getBaseDocumentFieldAlias(const DocumentSource* ds,
                                                         PathView docPath) const {
        auto stageId = getPreviousStageId(ds);
        if (!stageId) {
            return boost::none;
        }
        auto scopeId = _stages[stageId].scope;

        // The shortest resolved path found through the alias stored as {num components, path}.
        // The pair ordering minimizes the component count first and breaks ties lexicographically.
        std::pair<size_t, std::string> bestPrefixAlias{std::numeric_limits<size_t>::max(), {}};
        forEachBaseDocumentFieldAlias(scopeId, docPath, [&](std::string resolved) {
            size_t components = std::count(resolved.begin(), resolved.end(), '.') + 1;
            if (auto candidate = std::make_pair(components, std::move(resolved));
                candidate < bestPrefixAlias) {
                bestPrefixAlias = std::move(candidate);
            }
        });

        if (bestPrefixAlias.second.empty()) {
            return boost::none;
        }
        return FieldPath(bestPrefixAlias.second);
    }

    OrderedPathSet getAllBaseDocumentFieldAliases(const DocumentSource* ds,
                                                  PathView docPath) const {
        auto stageId = getPreviousStageId(ds);
        if (!stageId) {
            return {};
        }
        OrderedPathSet aliases;
        forEachBaseDocumentFieldAlias(_stages[stageId].scope, docPath, [&](std::string resolved) {
            aliases.insert(std::move(resolved));
        });
        return aliases;
    }

    void recompute(boost::optional<DocumentSourceContainer::const_iterator> stageIt = {}) {
        // Recomputing is equivalent to truncating to just before stageIt and then expanding back to
        // cover the complete pipeline.
        resize(stageIt.value_or(_container.begin()));
        resize(_container.end());
    }

    void resize(DocumentSourceContainer::const_iterator newEndIt) {
        ScopeGuard g([previousSize = _stages.size(), newEndIt, this] {
            auto newSize = _stages.size();
            LOGV2_DEBUG(12432301,
                        5,
                        "DependencyGraph::resize",
                        "previousSize"_attr = previousSize,
                        "newSize"_attr = newSize,
                        "pipelineSize"_attr = _container.size());
            if constexpr (kDebugBuild) {
                auto expectedSize =
                    static_cast<size_t>(std::distance(_container.begin(), newEndIt));
                tassert(
                    12432302,
                    fmt::format("DependencyGraph::resize produced wrong size: expected {}, got {}",
                                expectedSize,
                                newSize),
                    newSize == expectedSize);
            }
        });

        if (newEndIt == _container.begin()) {
            invalidate(StageId{0});
            return;
        }

        if (!_stages.empty() && truncateIfValid(newEndIt)) {
            return;
        }
        grow(newEndIt);
    }

    BSONObj toBSON() const;

    /// Implements DependencyGraph::getDeadFields. Sub-pipelines are not analyzed here.
    void collectDeadFields(std::vector<DeadField>& out) const {
        if (_stages.empty()) {
            return;
        }
        auto alive = computeAliveFields();
        std::string pathBuf;
        for (StageId stageId{0}; stageId < _stages.getNextId(); stageId.value++) {
            if (const auto& stage = _stages[stageId];
                stage.type == StageType::kSingleDocumentTransformation) {
                walkPotentiallyDeadFields(stage.scope, alive, pathBuf, out);
            }
        }
    }

private:
    using Bitset = DynamicBitset<size_t, 1>;

    class Serializer;

    static constexpr std::string_view kBaseDocumentLabel = "<base document>";

    std::string formatStage(StageId stageId) const {
        return fmt::format(
            "{}:{}", _stages[stageId].documentSource->getSourceName(), stageId.value);
    }

    std::string formatPathOrigin(const PathMatch& pathMatch) const {
        const auto stage = getPrevModifyingStage(pathMatch);
        if (!stage) {
            return std::string{kBaseDocumentLabel};
        }
        return formatStage(getStageId(stage.get()));
    }

    /// Checks whether we are allowed to assign and change types in the pipeline.
    bool isPipelineTypeInferenceEnabled() const {
        return feature_flags::gFeatureFlagQueryTypeInference.checkEnabled() &&
            _collectionMetadata.isPipelineTypeInferenceEnabled();
    }

    /// Checks agreement between the type and arrayness APIs.
    void verifyTypeAndArraynessConsistency(const PathMatch& match) const {
        if (!DependencyGraph::debugVerifyTypeAndArraynessConsistency_forTest.loadRelaxed() ||
            !feature_flags::gFeatureFlagQueryTypeInference.checkEnabled()) {
            return;
        }
        // The consistency check should not update metrics or type inference budget.
        const auto savedMetrics = *_metrics;
        const auto savedBudget = _budget ? boost::make_optional(*_budget) : boost::none;
        bool budgetExhausted = false;
        const auto restoreBudget = [&] {
            if (_budget) {
                budgetExhausted |= _budget->getRemaining() < 0;
                *_budget = *savedBudget;
            }
        };
        const auto pathType = getPathType(match);
        restoreBudget();
        const bool canBeArray = canPathBeArray(match);
        restoreBudget();
        *_metrics = savedMetrics;
        const bool typeCanBeArray = pathType.hasType(BSONType::array);
        if (!budgetExhausted && (canBeArray != typeCanBeArray)) {
            LOGV2_ERROR(13796302,
                        "Checking type and arrayness consistency",
                        "ns"_attr = _mainNss,
                        "path"_attr = match.path.fullPath(),
                        "pathType"_attr = pathType.toDebugString(),
                        "canPathBeArray"_attr = canBeArray,
                        "typeCanBeArray"_attr = typeCanBeArray);
            tasserted(13796303, "Type and arrayness disagree on arrays");
        }
    }

    bool canPathBeArray(const PathMatch& match) const {
        const bool canBeArray = [&] {
            if (!canPathBeArrayFromFieldMetadata(match)) {
                return false;
            }
            if (!feature_flags::gFeatureFlagQueryTypeInference.checkEnabled()) {
                return true;
            }
            return getPathType(match, true /*arraynessOnly*/).hasType(BSONType::array);
        }();
        LOGV2_DEBUG(13907002,
                    5,
                    "Returning arrayness for path",
                    "ns"_attr = _mainNss,
                    "path"_attr = match.path.fullPath(),
                    "origin"_attr = formatPathOrigin(match),
                    "canPathBeArray"_attr = canBeArray);
        return canBeArray;
    }

    /// Determines whether the field can be an array. For base document fields, which are not
    /// represented as Field nodes, checks the PathArrayness API. For fields introduced by stages,
    /// arrayness is determined by inspecting the FieldMetadata associated with the Field node.
    bool canPathBeArrayFromFieldMetadata(const PathMatch& match) const {
        const auto& prefix = match.prefix;
        const auto [fieldId, type] = match.field;

        switch (type) {
            case FieldMatchType::kExact:
                return canPrefixContainArrays(prefix) || _fields[fieldId].metadata.canFieldBeArray;
            case FieldMatchType::kShadowed: {
                if (canPrefixContainArrays(prefix) || _fields[fieldId].metadata.canFieldBeArray) {
                    return true;
                }

                // If the shadowing field comes from a stage with a sub-pipeline (e.g. $lookup),
                // resolve the suffix path against the sub-pipeline's graph.
                ScopeId declaringScopeId = _fields[fieldId].declaringScope;
                StageId declaringStageId = _scopes[declaringScopeId].stage;
                if (auto* subGraph = getSubpipelineForPath(declaringStageId, match.parsedPath)) {
                    return subGraph->canPathBeArray(nullptr, match.suffix());
                }

                // Check if the shadowing field has an alias to a collection path. If so, resolve
                // the full path and query the PathArrayness API with it.
                if (auto* alias = getCollectionAlias(fieldId)) {
                    return canCollectionFieldBeArray(buildDottedPath(*alias, match.suffix()));
                }
                // Walk the shadowing field's constant if it's array-free.
                if (!canPrefixContainArrays(prefix)) {
                    if (auto parent = getConstantForField(fieldId)) {
                        if (auto constant =
                                walkConstant(*std::move(parent), match.parsedSuffix())) {
                            return constant->isArray();
                        }
                    }
                }
                return true;
            }
            case FieldMatchType::kMissing:
                // Check the <missing> field's metadata: if it's known to be BSON Missing, the
                // field is definitely absent and cannot be an array. Otherwise, it's unknown.
                return !_fields[fieldId].metadata.knownToBeMissing ||
                    // If the prefix can contain arrays, the rename source could still yield an
                    // array even if the leaf is missing.
                    canPrefixContainArrays(prefix);
            case FieldMatchType::kBaseDocument:
                return canCollectionFieldBeArray(match.path.fullPath());
        }

        MONGO_UNREACHABLE_TASSERT(12266805);
    }

    /// Evaluates the type as if by ExpressionFieldPath. Used for testing.
    Type getType(const PathMatch& pathMatch, bool arraynessOnly = false) const {
        // We first infer type of the whole top-level document containing the path and then resolve
        // the type of the requested path against the result.
        auto pathType = resolvePathType(getDocumentType(pathMatch, arraynessOnly), pathMatch.path);
        LOGV2_DEBUG(14053701,
                    5,
                    "Returning type for path",
                    "ns"_attr = _mainNss,
                    "path"_attr = pathMatch.path.fullPath(),
                    "origin"_attr = formatPathOrigin(pathMatch),
                    "pathType"_attr = pathType.toDebugString());
        return pathType;
    }

    /**
     * Returns a document type containing the matched path.
     */
    Type getDocumentType(const PathMatch& pathMatch, bool arraynessOnly) const {
        if (_budget && !_budget->charge(pathMatch.parsedPath.size())) {
            return Type::anyObject();
        }

        // Each source of type information produces top-level document containing the matched path.
        // This allows prefix types to intersect first. Imagine two sources of a document type, A
        // and B (could be type from schema and type from $match).
        //
        // A = {x: {y: array|number}}
        // B = {x: array|{y: number}}
        //
        // Along the path 'x.y', source A tells us that 'x' is not array, but 'y' might be.
        // And source B tells us that 'y' is not array, but 'x' might be.
        //
        // resolvePath('x.y', A) => array|number
        // resolvePath('x.y', B) => any (since it traverses array on 'x')
        //
        // versus
        //
        // A ∩ B = {x: {y: number}}
        // resolvePath('x.y', A ∩ B) => number

        //  We start with the type from the graph, and then apply the narrowing on top.
        Type rootType = getDocumentTypeFromGraph(pathMatch, arraynessOnly);
        LOGV2_DEBUG(13907003,
                    5,
                    "Type before match narrowing",
                    "ns"_attr = _mainNss,
                    "path"_attr = pathMatch.path.fullPath(),
                    "origin"_attr = formatPathOrigin(pathMatch),
                    "pathType"_attr = resolvePathType(rootType, pathMatch.path).toDebugString());
        if (rootType.isNever() || !_collectionMetadata.isPipelineTypeInferenceEnabled()) {
            return rootType;
        }
        return narrowTypeByMatchStages(std::move(rootType), pathMatch, arraynessOnly);
    }

    /**
     * Attempt to narrow the type of the queried path using relevant $match stages.
     */
    Type narrowTypeByMatchStages(Type rootType,
                                 const PathMatch& pathMatch,
                                 bool arraynessOnly) const {
        const auto beforeNarrowing = getTypeForNarrowingCheck(rootType, pathMatch.path);

        Timer timer{_metrics->tickSource};
        bool foundStages = false;
        const ts::PathFilter pathFilter{pathMatch.path, arraynessOnly};
        forEachPossiblyNarrowingStage(
            pathMatch, [&](const DocumentSourceMatch& match, StageId matchId) {
                if (_budget && !_budget->chargeNarrowing(*match.getMatchExpression())) {
                    return false;
                }
                foundStages = true;
                rootType = ts::narrowType(
                    std::move(rootType), match.getMatchExpression(), true, pathFilter);
                LOGV2_DEBUG(13907004,
                            5,
                            "Type after match narrowing",
                            "ns"_attr = _mainNss,
                            "path"_attr = pathMatch.path.fullPath(),
                            "origin"_attr = formatPathOrigin(pathMatch),
                            "pathType"_attr =
                                resolvePathType(rootType, pathMatch.path).toDebugString(),
                            "stage"_attr = formatStage(matchId),
                            "match"_attr = redact(match.getMatchExpression()->serialize()));
                return !rootType.isNever();
            });
        if (!foundStages) {
            // Don't update counters if we didn't actually have any $match stages.
            return rootType;
        }

        _metrics->numTypeNarrowingRequests++;
        _metrics->typeNarrowingTimeMicros += timer.micros();
        const auto afterNarrowing = getTypeForNarrowingCheck(rootType, pathMatch.path);
        if (beforeNarrowing != afterNarrowing) {
            _metrics->numEffectiveTypeNarrowingRequests++;
            if (beforeNarrowing.hasType(BSONType::array) &&
                !afterNarrowing.hasType(BSONType::array)) {
                _metrics->numEffectiveNonArrayTypeNarrowingRequests++;
            }
        }
        return rootType;
    }

    /**
     * Returns the type cached for the field, if there is one, or the type determined by the
     * associated FieldMetadata.
     */
    Type getFieldTypeFromMetadata(FieldId fieldId) const {
        if (auto cachedType = getCachedType(fieldId); cachedType) {
            return *cachedType;
        }
        if (auto constant = getConstantForField(fieldId); constant) {
            auto it = _constantTypes.find(fieldId);
            if (it == _constantTypes.end()) {
                it = _constantTypes.emplace(fieldId, Type::fromValue(*constant)).first;
            }
            return it->second;
        }
        const auto& metadata = _fields[fieldId].metadata;
        if (metadata.knownToBeMissing) {
            return Type::missing();
        }
        if (!metadata.canFieldBeArray) {
            return complementOf(Type::anyArray());
        }
        return Type::any();
    }

    /**
     * Takes the type for a field and constructs a nested object type, where the field type is
     * nested inside the matched path.
     */
    Type createDocumentFromLeafMatch(Type leafType, const PathMatch& match) const {
        auto objectWithField = [](std::string_view field, Type type) {
            auto obj = Type::anyObject();
            obj.setField(field, type);
            return obj;
        };

        const auto& prefix = match.prefix;
        std::vector<std::string_view> components = match.path.components();
        auto leafName = components[match.prefix.size()];
        Type currentType = objectWithField(leafName, leafType);

        // The loop builds the prefix of the path, e.g. for 'a.b.c', it starts with
        // {c: leafType}, and adds the non-object alternatives of the prefix.
        // for i = 1: {b: {c: leafType}|alternatives}
        // for i = 0: {a: {b: {c: leafType}|alternatives}|alternatives}
        for (auto i = std::ssize(prefix) - 1; i >= 0; --i) {
            auto fieldName = components[i];
            // The type of the field *without* the shape - the shape will come from currentType.
            auto prefixType = getFieldTypeFromMetadata(prefix[i]);
            if (!prefixType.hasType(BSONType::object)) {
                // If the prefix does not allow objects, we do not add an object alternative.
                // This can happen with arrays for example, if you have:
                // a: array
                // {$set: {a.b: 1}}
                // We want a: array
                // We do NOT want a: array|{b: 1}, since that falsely suggests an object option,
                // when in fact we do not have it.
                // Similar cases with {$project: {a.b: 0}} which does not imply a: {b: missing}.
                currentType = objectWithField(fieldName, std::move(prefixType));
                continue;
            }
            prefixType = unionOf(std::move(prefixType), Type::anyObject());
            // The shape + all other non-object types.
            currentType = unionOf(std::move(currentType), complementOf(Type::anyObject()));
            // Intersect to keep the currentType's shape and the alternatives from prefixType.
            currentType = intersectionOf(std::move(currentType), std::move(prefixType));
            currentType = objectWithField(fieldName, std::move(currentType));
        }
        return currentType;
    }

    /**
     * Returns an object type containing the path, with type information filled in from the graph
     * and possibly a subpipeline.
     */
    Type getDocumentTypeFromGraph(const PathMatch& pathMatch, bool arraynessOnly) const {
        Type fieldType = Type::any();
        switch (pathMatch.field.type) {
            case FieldMatchType::kExact:
                fieldType = getFieldTypeFromMetadata(pathMatch.field.fieldId);
                break;
            case FieldMatchType::kShadowed: {
                fieldType = getFieldTypeFromMetadata(pathMatch.field.fieldId);
                bool canBeMissing = false;
                if (auto* subGraph =
                        getSubpipelineForValuePreservingPath(pathMatch, canBeMissing)) {
                    auto embeddedType = subGraph->_impl->getDocumentType(
                        subGraph->_impl->lookupPath(nullptr, pathMatch.suffix()), arraynessOnly);
                    if (canBeMissing) {
                        embeddedType = unionOf(std::move(embeddedType), Type::missing());
                    }
                    fieldType = intersectionOf(std::move(fieldType), std::move(embeddedType));
                }
                if (auto* alias = getCollectionAlias(pathMatch.field.fieldId)) {
                    const auto aliasPath = buildDottedPath(*alias);
                    const auto collectionPath = buildDottedPath(*alias, pathMatch.suffix());
                    auto aliasPathType =
                        getFieldAtPath(getDocumentTypeFromCollection(collectionPath), aliasPath);
                    // The fieldType already encodes the arrayness of the field. The alias is
                    // assigned transitively, and could go through an array-containing prefix.
                    // Example:
                    // [{$set: {'p.x': '$a'}}, {$set: {y: '$p.x.b'}}]
                    // If 'p' is an array, 'y' can be an array even if 'a.b' is an object.
                    // For 'y.c', fieldType correctly includes the array. Clearing it here would
                    // incorrectly infer 'y.c' as non-array.
                    fieldType = intersectionOf(std::move(fieldType),
                                               unionOf(std::move(aliasPathType), Type::anyArray()));
                }
                break;
            }
            case FieldMatchType::kMissing:
                fieldType = getFieldTypeFromMetadata(pathMatch.field.fieldId);
                break;
            case FieldMatchType::kBaseDocument: {
                auto rootType = getDocumentTypeFromCollection(pathMatch.path);
                // Only an output object prefix holds the leaf, and input prefix arrays stay arrays.
                fieldType = getFieldAtPath(std::move(rootType),
                                           *pathMatch.path.takeFirst(pathMatch.prefix.size() + 1));
                break;
            }
        }
        return createDocumentFromLeafMatch(fieldType, pathMatch);
    }

    /// Returns the type of the field from the types side table.
    boost::optional<Type> getCachedType(FieldId field) const {
        auto it = _types.find(field);
        if (it == _types.end()) {
            return boost::none;
        }
        return it->second;
    }

    /**
     * Returns the document type of the collection holding the matched path, with arrays removed
     * where the collection's path arrayness proves them absent.
     */
    Type getDocumentTypeFromCollection(PathView path) const {
        const std::string_view topLevelField = path.front();
        Type rootType = Type::anyObject();
        rootType.setField(topLevelField, getTypeFromSchema(topLevelField));
        if (!ts::canPathBeArray(rootType, path)) {
            return rootType;
        }
        return ts::intersectionOf(std::move(rootType), getConstraintFromPathArrayness(path));
    }

    /**
     * Returns a Type encoding the PathArrayness information for the given path.
     */
    Type getConstraintFromPathArrayness(PathView path) const {
        // Probe prefixes, until we exhaust the path.
        // For 'a.b.c', check 'a.b.c' then 'a.b', then 'a'.
        for (boost::optional<PathView> prefix = path; prefix; prefix = prefix->removeLast()) {
            if (!canCollectionFieldBeArray(prefix->fullPath())) {
                return nonArrayPathType(*prefix);
            }
        }
        return Type::any();
    }

    boost::intrusive_ptr<DocumentSource> getPrevModifyingStage(const PathMatch& match) const {
        if (!match.field.fieldId) {
            return nullptr;
        }
        StageId declaringStageId = _scopes[_fields[match.field.fieldId].declaringScope].stage;
        return _stages[declaringStageId].documentSource;
    }

    /// Returns the DocumentSource of the stage that declared the given scope.
    const DocumentSource* getDeclaringDocumentSource(ScopeId scopeId) const {
        StageId stageId = _scopes[scopeId].stage;
        return _stages[stageId].documentSource.get();
    }

    /**
     * Returns a bitset of FieldIds whose value is needed downstream: present in some stage's
     * dependencies, surviving in the pipeline's final output scope, or transitively required
     * by another alive field's dependencies.
     *
     * Deadness is transitive: single-document transformation stages (e.g. $set, $project, $unset,
     * $replaceWith) contribute only their per-field dependencies, propagated when one of their
     * declared fields is shown to be needed downstream. A chain of such stages whose final output
     * is unused is therefore considered dead.
     */
    Bitset computeAliveFields() const {
        Bitset alive(_fields.size());
        if (_stages.empty()) {
            return alive;
        }

        std::vector<FieldId> worklist;
        auto markAlive = [&](FieldId fieldId) {
            if (fieldId && !alive.test(fieldId.value)) {
                alive.set(fieldId.value);
                worklist.push_back(fieldId);
            }
        };
        auto markAllScopeFieldsAlive = [&](ScopeId scopeId) {
            if (scopeId) {
                for (auto&& [name, fieldId] : _scopes[scopeId].fields) {
                    markAlive(fieldId);
                }
                // The 'missing' field is always alive.
                markAlive(_scopes[scopeId].missingField);
            }
        };
        // A 'whole document' dependency covers every field visible at the stage's input, which is
        // the scope produced by the previous stage. For the first stage that is the base document,
        // but base-document fields are not represented in the graph, so there is nothing to mark.
        auto markPredecessorScopeAlive = [&](StageId scopeId) {
            if (scopeId > StageId(0)) {
                StageId prevStage{scopeId.value - 1};
                markAllScopeFieldsAlive(_stages[prevStage].scope);
            }
        };
        auto markDependenciesAlive = [&](const FieldDependencies& deps, StageId scopeId) {
            if (deps.dependsOnWholeDocument()) {
                markPredecessorScopeAlive(scopeId);
            } else {
                for (FieldId dep : deps) {
                    markAlive(dep);
                }
            }
        };

        // Eagerly mark the stage-level dependencies of stages that are always alive. We currently
        // consider everything except single doc transformation stages to be always alive.
        for (StageId stageId{0}; stageId.value < static_cast<int32_t>(_stages.size());
             stageId.value++) {
            if (_stages[stageId].type != StageType::kSingleDocumentTransformation) {
                markDependenciesAlive(_stages[stageId].dependencies, stageId);
            }
        }
        markAllScopeFieldsAlive(_stages.back().scope);

        // Walk the dependency graph depth-first: pop the most recently marked field and propagate
        // its per-field dependencies. Stage-level dependencies of the remaining stages were already
        // marked above.
        while (!worklist.empty()) {
            FieldId aliveField = worklist.back();
            worklist.pop_back();
            const auto& field = _fields[aliveField];
            const StageId stageId = _scopes[field.declaringScope].stage;
            markDependenciesAlive(field.dependencies, stageId);
        }
        return alive;
    }

    /// Emits a DeadField for each leaf field newly declared by the stage that owns 'scopeId' (or
    /// any of its embedded scopes) and is not in 'alive'. The 'pathBuf' parameter is reused across
    /// recursive calls to avoid reallocating the string buffer separately for each field.
    void walkPotentiallyDeadFields(ScopeId scopeId,
                                   const Bitset& alive,
                                   std::string& pathBuf,
                                   std::vector<DeadField>& out) const {
        const StageId stageId = _scopes[scopeId].stage;
        for (auto&& [nameId, fieldId] : _scopes[scopeId].fields) {
            if (!fieldId) {
                continue;
            }

            const auto& field = _fields[fieldId];
            if (_scopes[field.declaringScope].stage != stageId) {
                continue;
            }

            const bool hasOwnEmbeddedScope = field.embeddedScope != ScopeId::none() &&
                _scopes[field.embeddedScope].stage == stageId;
            const bool isDead = !hasOwnEmbeddedScope && !alive.test(fieldId.value);
            if (!isDead && !hasOwnEmbeddedScope) {
                continue;
            }

            ScopedPathComponent component{pathBuf, _strings.get(nameId)};
            if (isDead) {
                out.push_back(DeadField{_stages[stageId].documentSource,
                                        FieldPath{pathBuf,
                                                  /*precomputeHashes=*/false,
                                                  /*validateFieldNames=*/false}});
            }
            if (hasOwnEmbeddedScope) {
                walkPotentiallyDeadFields(field.embeddedScope, alive, pathBuf, out);
            }
        }
    }

    /**
     * Declares a scope (or embedded scope), which is defined by the given state and
     * inherits fields from parentScope (if any). The scope missing field is also created.
     */
    void declareScope(StageId stage, ScopeId exhaustiveScope, ScopeId parentScope) {
        auto scopeId = _scopes.getNextId();
        auto missingField = _fields.append(Field{scopeId});
        _scopes.append(Scope{stage, exhaustiveScope, missingField});
        if (parentScope) {
            _scopes[scopeId].fields = _scopes[parentScope].fields;
        }
    }

    /**
     * Encapsulates information needed to define or include a path in a given scope.
     */
    struct DeclarationCursor {
        /// Path that remains to be processed at the current depth.
        ParsedPathView remainingPath() const {
            return fullPath.subspan(depth);
        }
        /// Path from the root to the current depth.
        ParsedPathView pathToCursor() const {
            return fullPath.subspan(0, depth + 1);
        }

        /// The full path that is being declared or included from the root.
        ParsedPathView fullPath;
        /// The policy for modifying the non-leaf components of the path.
        ModifiedPrefixPolicy prefixPolicy;
        /// The scope being built.
        ScopeId scope;
        /// The number of levels descended on the full path.
        size_t depth = 0;
    };

    /**
     * Returns the matching field from the previous stage.
     */
    FieldMatch lookupPriorField(const DeclarationCursor& cursor) const {
        auto stage = _scopes[cursor.scope].stage;
        if (stage == StageId{0}) {
            return FieldMatch::baseDocument();
        }
        return lookupField(_stages[StageId{stage.value - 1}].scope, cursor.pathToCursor());
    }

    /**
     * Declare a field for the given (possibly dotted) path in the cursor's scope.
     * For a path like 'a.b' declares 'a' with embedded scope holding 'b'.
     * If 'a' already exists, any fields are preserved.
     * The 'metadata' is assigned to the declared field 'a.b'. The declared field's dependencies
     * start out empty: callers populate them in place via 'lastDeclaredField()'.
     * Returns the FieldId for the base component in path (for 'a.b' returns 'a').
     * 'prefixPolicy' dictates whether the modification preserves arrays on the base field. When
     * kEnsureObjects, writing to 'a.b' modifies 'a' to a plain object: if 'a' can be an array,
     * 'a.c' from a prior stage may be discarded, so sibling subfields cannot be inherited.
     * An array-preserving modification such as '{$project: {"a.b": "$x"}}' traverses 'a'
     * element-wise, so 'a' keeps its prior arrayness even though the new root is otherwise empty.
     */
    FieldId declareField(DeclarationCursor cursor, FieldMetadata metadata = {}) {
        const ParsedPathView path = cursor.remainingPath();
        const ScopeId scope = cursor.scope;
        // Declaring 'a' should create field 'a' and exit.
        if (path.size() == 1) {
            auto field = _fields.append(Field{scope, ScopeId::none(), metadata});
            _scopes[scope].fields[path.front()] = field;
            return field;
        }

        // Declaring a.b should use the scope for 'a' or declare a new embedded scope, in which to
        // create the subpath 'b'.
        auto basePath = path.subspan(0, 1);

        // Check if we already have 'a' in the current scope that we are building. If we do, we will
        // preserve any fields it may already contain.
        auto [existingBaseField, existingBaseFieldType] = lookupField(scope, basePath);

        auto [priorBaseField, priorBaseFieldType] = lookupPriorField(cursor);

        // Under an array-preserving operation, when declaring the base field for the first time in
        // an exhaustive scope (the kMissing check), we preserve the metadata of the parent scope's
        // base field. This is the case of {$project: {'a.b': 1}} where we keep 'a's arrayness but
        // not its fields.
        bool redeclaresBaseInExhaustiveScope = preservesPrefixArrays(cursor.prefixPolicy) &&
            existingBaseFieldType == FieldMatchType::kMissing &&
            _scopes[scope].exhaustiveScope == scope && priorBaseField &&
            priorBaseFieldType != FieldMatchType::kShadowed;

        bool canReuseBaseField = [&] {
            switch (existingBaseFieldType) {
                case FieldMatchType::kExact:
                    return _fields[existingBaseField].declaringScope == scope &&
                        _fields[existingBaseField].embeddedScope;
                case FieldMatchType::kShadowed:
                case FieldMatchType::kMissing:
                case FieldMatchType::kBaseDocument:
                    return false;
            }
            MONGO_UNREACHABLE_TASSERT(12227301);
        }();

        // Scope for declaring 'b' field of 'a'.
        FieldId newBaseField;
        if (canReuseBaseField) {
            // We already have such base field in the current scope. We can mutate the scope in this
            // case.
            newBaseField = existingBaseField;
            // It is valid to compose the operations on a single base field:
            // {$project: {'a.b': 1, 'a.c': '$c'}}
            // Inclusion reads the input and writes to an initially empty output, omitting
            // scalar 'a'. Computation reads and modifies the current output prefix, creating an
            // object if missing. Their order does not matter: inclusion maps scalars to
            // missing, computation maps scalars or missing to object, and inclusion preserves
            // object. And all preserve arrays.
            transformBaseFieldType(newBaseField, cursor.prefixPolicy);
        } else if (redeclaresBaseInExhaustiveScope) {
            // The base is redeclared by an exhaustive stage: its embedded scope starts empty and
            // is exhaustive on itself, since only the paths this stage declares survive.
            auto embeddedScope = _scopes.getNextId();
            newBaseField = _fields.append(Field{scope, embeddedScope});
            declareScope(_scopes[scope].stage, /*exhaustiveScope=*/embeddedScope, ScopeId::none());
            // The output's array shape still derives from the prior value that is traversed.
            _fields[newBaseField].dependencies.insert(priorBaseField);
            _scopes[scope].fields[basePath.front()] = newBaseField;
            populateBaseFieldMetadata(newBaseField, cursor.pathToCursor(), cursor.prefixPolicy);
        } else {
            // No such field, we need to declare it and an embedded scope;
            // OR existing base field from previous scope, we need to re-declare the base here with
            // updated embedded scope.
            auto embeddedScope = _scopes.getNextId();
            newBaseField = _fields.append(Field{scope, embeddedScope});

            auto [exhaustiveEmbeddedScope, parentEmbeddedScope] =
                resolveNewBaseFieldScopes(scope,
                                          cursor.prefixPolicy,
                                          {existingBaseField, existingBaseFieldType},
                                          embeddedScope,
                                          cursor.pathToCursor());

            if (parentEmbeddedScope) {
                // The new field depends on the previous field, since it inherits paths.
                _fields[newBaseField].dependencies.insert(existingBaseField);
            }
            declareScope(_scopes[scope].stage, exhaustiveEmbeddedScope, parentEmbeddedScope);
            _scopes[scope].fields[basePath.front()] = newBaseField;
            populateBaseFieldMetadata(newBaseField, cursor.pathToCursor(), cursor.prefixPolicy);
        }

        // Finally, declare the subPath in the embeddedScope we found or created.
        auto embeddedField = declareField(
            DeclarationCursor{
                cursor.fullPath,
                cursor.prefixPolicy,
                _fields[newBaseField].embeddedScope,
                cursor.depth + 1,
            },
            metadata);
        _fields[newBaseField].dependencies.insert(embeddedField);
        return newBaseField;
    }

    /**
     * Returns the leaf Field declared by an immediately preceding 'declareField()' call. The
     * leaf is always the most recently appended Field node.
     */
    FieldId lastDeclaredField() const {
        tassert(11939203, "Expected to have at least one Field", !_fields.empty());
        return _fields.getLastId();
    }

    /**
     * Returns the ScopeIds for a new base field.
     * 'existingBase' is the result of looking up the base field in the current scope.
     * 'embeddedScope' is the ScopeId for the new scope that will be created for the base field.
     */
    std::pair<ScopeId, ScopeId> resolveNewBaseFieldScopes(ScopeId scopeId,
                                                          ModifiedPrefixPolicy prefixPolicy,
                                                          FieldMatch existingBase,
                                                          ScopeId embeddedScope,
                                                          ParsedPathView pathToBaseField) const {
        auto [existingBaseField, existingBaseFieldType] = existingBase;
        // If the base field we matched was not exactly known, we cannot inherit anything.
        bool canInheritFieldsFromBase = [&]() {
            switch (existingBaseFieldType) {
                case FieldMatchType::kExact:
                case FieldMatchType::kBaseDocument:
                    return true;
                case FieldMatchType::kMissing:
                case FieldMatchType::kShadowed:
                    // We cannot inherit anything for the embeddedScope of "a.b" (the base field we
                    // are resolving), if we matched "a" (without embeddedScope) or if the field is
                    // missing in "a".
                    return false;
            }
            MONGO_UNREACHABLE_TASSERT(13916501);
        }();

        // The prior embedded scope (sibling subfields) is only safe to inherit when the base
        // field's existing contents are guaranteed to survive the modification:
        //   - array-preserving policies
        //   - kEnsureObjects + non-array base
        bool isParentEmbeddedScopePreserved = [&]() {
            if (!canInheritFieldsFromBase) {
                return false;
            }
            switch (prefixPolicy) {
                case ModifiedPrefixPolicy::kPreserveArraysAndScalars:
                case ModifiedPrefixPolicy::kPreserveArraysAndOmitScalars:
                case ModifiedPrefixPolicy::kPreserveArraysAndCreateObjects:
                    return true;
                case ModifiedPrefixPolicy::kEnsureObjects: {
                    bool prefixCanBeArray;
                    if (existingBaseField &&
                        _scopes[_fields[existingBaseField].declaringScope].stage ==
                            _scopes[scopeId].stage) {
                        // The field was declared by this stage, e.g. the <missing> field of $group.
                        prefixCanBeArray = _fields[existingBaseField].metadata.canFieldBeArray;
                    } else {
                        prefixCanBeArray = canPathBeArray(getDeclaringDocumentSource(scopeId),
                                                          buildDottedPath(pathToBaseField));
                    }
                    return !prefixCanBeArray;
                }

                case ModifiedPrefixPolicy::kNotSupported:
                    return false;
            }
            MONGO_UNREACHABLE_TASSERT(12569301);
        }();

        // Determines whether any fields are inherited from a parent scope.
        ScopeId parentEmbeddedScope = [&]() {
            if (isParentEmbeddedScopePreserved && existingBaseField) {
                return _fields[existingBaseField].embeddedScope;
            }
            return ScopeId::none();
        }();

        // Determines where unknown subfields originates.
        ScopeId exhaustiveEmbeddedScope = [&]() {
            if (!isParentEmbeddedScopePreserved) {
                // If the parent scope is discarded, then exhaustive scope is this one.
                return embeddedScope;
            }
            if (!existingBaseField) {
                // No previous field -> base collection.
                return ScopeId::none();
            }
            if (!parentEmbeddedScope) {
                // Previous field is a leaf in a non-exhaustive scope -> this new scope
                return embeddedScope;
            }
            if (auto previousExhaustiveScope =
                    _scopes[_fields[existingBaseField].declaringScope].exhaustiveScope) {
                // Previous field's scope is exhaustive -> inherit it.
                return previousExhaustiveScope;
            }
            // The parent's scope is the exhaustive scope.
            return parentEmbeddedScope;
        }();

        return {exhaustiveEmbeddedScope, parentEmbeddedScope};
    }

    /**
     * Includes the field from the parent scope into the given scope.
     * This has the semantics of an inclusion projection.
     */
    void includeField(DeclarationCursor cursor) {
        const ParsedPathView path = cursor.remainingPath();
        const ScopeId scope = cursor.scope;
        auto [priorBaseField, priorBaseFieldType] = lookupPriorField(cursor);

        // Including 'a' should reference field 'a' and exit.
        if (path.size() == 1) {
            _scopes[scope].fields[path.front()] = priorBaseField;
            return;
        }

        // Including a.b:
        // - if 'a' already included in the current scope (maybe 'a.c' was included), call
        // includeField for 'b'.
        // - if 'a' is not included in the current scope, declare 'a', then include 'b' into it.
        auto basePath = path.subspan(0, 1);
        auto subPath = path.subspan(1);

        bool shadowedByParent =
            priorBaseFieldType == FieldMatchType::kExact && !_fields[priorBaseField].embeddedScope;

        // Parent is a leaf (scalar / missing / unknown) that shadows the subpath. If we know
        // the parent's constant, walk it to tighten the included field's metadata and constant.
        if (shadowedByParent) {
            boost::optional<Value> constant;
            if (auto parent = getConstantForField(priorBaseField)) {
                constant = walkConstant(*std::move(parent), subPath);
            }
            FieldMetadata metadata{};
            if (constant && constant->missing()) {
                // Arrayness based on other constant values is handled later in setConstant().
                updateMetadataForMissingValue(metadata);
            } else if (!constant) {
                const auto* ds = getDeclaringDocumentSource(scope);
                metadata.canFieldBeArray = canPathBeArray(ds, buildDottedPath(cursor.fullPath));
            }
            declareField(cursor, metadata);
            const FieldId leafFieldId = lastDeclaredField();
            _fields[leafFieldId].dependencies.insert(priorBaseField);
            if (constant) {
                setConstant(leafFieldId, *std::move(constant));
            }
            return;
        }

        auto [existingBaseField, existingBaseFieldType] = lookupField(scope, basePath);
        switch (existingBaseFieldType) {
            case FieldMatchType::kExact:
                // Due to the rule that we cannot have clashing paths, we know that we cannot have
                // just "include a" and then "include a.b".
                tassert(11937306, "Clashing paths", _fields[existingBaseField].embeddedScope);
                // Since we are calling includeField, we expect that we cannot already have 'a'
                // included trivially either.
                tassert(
                    11936307, "Already exists", _fields[existingBaseField].declaringScope == scope);
                // 'a' is already defined in the current scope.
                includeField(DeclarationCursor{cursor.fullPath,
                                               cursor.prefixPolicy,
                                               _fields[existingBaseField].embeddedScope,
                                               cursor.depth + 1});
                break;
            case FieldMatchType::kShadowed:
            case FieldMatchType::kMissing:
            case FieldMatchType::kBaseDocument:
                // 'a' is not included in the current scope, so we need to declare it then include
                // 'b'.
                FieldId newBaseField = declareField(DeclarationCursor{
                    cursor.pathToCursor(), cursor.prefixPolicy, scope, cursor.depth});
                _fields[newBaseField].dependencies.insert(priorBaseField);
                ScopeId newEmbeddedScope = _scopes.getNextId();
                declareScope(_scopes[scope].stage, newEmbeddedScope, ScopeId::none());
                _fields[newBaseField].embeddedScope = newEmbeddedScope;
                populateBaseFieldMetadata(newBaseField, cursor.pathToCursor(), cursor.prefixPolicy);
                includeField(
                    {cursor.fullPath, cursor.prefixPolicy, newEmbeddedScope, cursor.depth + 1});
                break;
        }
    }

    /// Looks up `path` at the input of `ds`. Similar to `lookupField()`, but returns the full path
    /// (i.e. both the matched prefix and the suffix if the field was shadowed). See the comment on
    /// `PathMatch` for more.
    PathMatch lookupPath(const DocumentSource* ds, PathView path, ParsedPath parsedPath) const {
        StageId stageId = getPreviousStageId(ds);
        PathMatch result{path, std::move(parsedPath), stageId, FieldMatch::baseDocument()};
        if (stageId) {
            result.field = lookupField(_stages[stageId].scope, result.parsedPath, &result.prefix);
        }
        return result;
    }

    PathMatch lookupPath(const DocumentSource* ds, PathView path) const {
        return lookupPath(ds, path, parsePath(path));
    }

    /**
     * Gets the Field node that defines the given path in the given scope.
     * The traversed base fields are appended to 'prefix' (if provided).
     */
    FieldMatch lookupField(ScopeId scopeId,
                           ParsedPathView path,
                           FieldList* prefix = nullptr) const {
        tassert(11937401, "Missing scopeId", scopeId);

        const auto& scope = _scopes[scopeId];
        auto fieldNameId = path.front();
        if (auto it = scope.fields.find(fieldNameId); it != scope.fields.end()) {
            auto fieldId = it->second;
            if (!fieldId) {
                // Not found.
                return FieldMatch::baseDocument();
            }
            if (path.size() == 1) {
                // This is the last component in the dotted path we're looking for.
                return FieldMatch::exact(fieldId);
            }
            if (!_fields[fieldId].embeddedScope) {
                // We found 'a', but it has no embedded scope and we are looking for 'a.b'.
                return FieldMatch::shadowed(fieldId);
            }
            if (prefix) {
                prefix->push_back(fieldId);
            }
            // We're resolving a dotted path and there are known subpaths.
            return lookupField(_fields[fieldId].embeddedScope, path.subspan(1), prefix);
        }

        if (scope.exhaustiveScope) {
            // The field is not explicitly known in the graph but we know the scope that could
            // have modified it. The <missing> field's metadata indicates whether the field is
            // truly absent (knownToBeMissing) or merely unknown.
            return FieldMatch::missing(_scopes[scope.exhaustiveScope].missingField);
        }

        // The field is coming from the document.
        return FieldMatch::baseDocument();
    }

    /**
     * Returns the collection path alias for the given field, or nullptr if none.
     */
    const ParsedPath* getCollectionAlias(FieldId fieldId) const {
        auto it = _collectionAliases.find(fieldId);
        return it != _collectionAliases.end() ? &it->second : nullptr;
    }

    /**
     * Returns the old path from the rename for the given field, or nullptr if none.
     */
    const std::string* getRenameOldPath(FieldId fieldId) const {
        auto it = _renames.find(fieldId);
        return it != _renames.end() ? &it->second : nullptr;
    }

    /// Record 'value' as the known constant for 'fieldId'. No-op for missing values. Callers
    /// use 'updateMetadataForMissingValue()' to mark a field known-missing.
    void setConstant(FieldId fieldId, Value value) {
        if (value.missing()) {
            return;
        }
        updateMetadataForConstant(_fields[fieldId].metadata, value);
        _constants[fieldId] = std::move(value);
    }

    /// Records `type` as the known type for `fieldId`.
    void setType(FieldId fieldId, Type type) {
        if (type == Type::any()) {
            // any is not stored, since it's not informative.
            if (_types.erase(fieldId)) {
                // If we did have a non-any type, we need to reset the metadata.
                updateMetadataForType(_fields[fieldId].metadata, type);
            }
            return;
        }
        updateMetadataForType(_fields[fieldId].metadata, type);
        _types.insert_or_assign(fieldId, std::move(type));
    }

    /// Returns the field's known constant Value, or boost::none if none is tracked.
    /// 'knownToBeMissing' is separate — check the field's metadata for that.
    boost::optional<Value> getConstantForField(FieldId fieldId) const {
        if (!fieldId || !_fields[fieldId].metadata.hasConstant) {
            return boost::none;
        }
        auto it = _constants.find(fieldId);
        tassert(11939202, "hasConstant=true but field not in _constants", it != _constants.end());
        return it->second;
    }

    /// Walk 'value' for each interned-id component in 'path'. Returns Value() (missing)
    /// when a scalar is hit mid-walk, boost::none when not statically determinable
    /// (empty path, array traversal, unknown/non-interned name, FieldRef-malformed component).
    boost::optional<Value> walkConstant(Value value, ParsedPathView path) const {
        if (path.empty()) {
            return boost::none;
        }
        for (auto&& fieldNameId : path) {
            if (fieldNameId && _strings.get(fieldNameId).empty()) {
                // Malformed dotted paths (e.g. "a.") produce an interned empty component:
                // conservatively treat the path as unknown.
                return boost::none;
            }
            if (value.isArray()) {
                // We bail on arrays for simplicity.
                // TODO(SERVER-126809): We could do something smarter here.
                return boost::none;
            }
            if (!value.isObject()) {
                return Value();
            }
            if (!fieldNameId) {
                return boost::none;
            }
            value = value.getDocument()[_strings.get(fieldNameId)];
        }
        return value;
    }

    bool canCollectionFieldBeArray(std::string_view path) const {
        const bool canBeArray = _collectionMetadata.canPathBeArray(path, _mainNss);
        LOGV2_DEBUG(13907006,
                    5,
                    "Querying collection path arrayness",
                    "ns"_attr = _mainNss,
                    "path"_attr = path,
                    "canPathBeArray"_attr = canBeArray);
        return canBeArray;
    }

    /**
     * Returns true if the prefix of the given collection path can be an array.
     */
    bool canCollectionFieldPrefixBeArray(const ParsedPath& collectionPath) const {
        if (collectionPath.size() <= 1) {
            return false;
        }
        auto prefix =
            buildDottedPath(ParsedPath(collectionPath.begin(), std::prev(collectionPath.end())));
        return canCollectionFieldBeArray(prefix);
    }

    /**
     * Populate metadata when a base field is redefined.
     */
    void populateBaseFieldMetadata(FieldId newBaseFieldId,
                                   ParsedPathView pathToBaseField,
                                   ModifiedPrefixPolicy prefixPolicy) {
        Field& field = _fields[newBaseFieldId];
        tassert(13144901, "Base field should have an embeddedScope", field.embeddedScope);

        // Check the arrayness/type of the base path at the input of the stage declaring the field.
        const auto* ds = getDeclaringDocumentSource(field.declaringScope);
        const std::string path = buildDottedPath(pathToBaseField);
        auto priorField = lookupPath(ds, path);

        if (isPipelineTypeInferenceEnabled()) {
            auto type =
                ts::transformation::getTransformedPrefixType(getType(priorField), prefixPolicy);
            // This also updates the field metadata.
            setType(newBaseFieldId, type);
        } else {
            field.metadata.canFieldBeArray = canPathBeArray(priorField);
            if (prefixPolicy == ModifiedPrefixPolicy::kEnsureObjects) {
                // The modification modifies 'a' to a plain object, so 'a' is no longer an array.
                _fields[newBaseFieldId].metadata.canFieldBeArray = false;
            }
        }
    }

    /**
     * Applies another modification of the stage to the type of a base field it already redefined,
     * as the stage applies its modifications in turn to the same document.
     */
    void transformBaseFieldType(FieldId fieldId, ModifiedPrefixPolicy prefixPolicy) {
        if (!isPipelineTypeInferenceEnabled()) {
            return;
        }
        auto currentType = getCachedType(fieldId).value_or(Type::any());
        setType(fieldId,
                ts::transformation::getTransformedPrefixType(std::move(currentType), prefixPolicy));
    }

    /**
     * Returns true if any field in the list can contain arrays.
     */
    bool canPrefixContainArrays(const FieldList& prefix) const {
        for (auto& containingField : prefix) {
            if (_fields[containingField].metadata.canFieldBeArray) {
                return true;
            }
        }
        return false;
    }

    /**
     * Joins the given parsed path and the given suffix by '.'.
     */
    std::string buildDottedPath(const ParsedPath& path,
                                boost::optional<PathView> suffix = boost::none) const {
        str::stream ss;
        for (size_t i = 0; i < path.size(); i++) {
            if (i > 0) {
                ss << '.';
            }
            ss << _strings.get(path[i]);
        }
        if (suffix) {
            if (!path.empty()) {
                ss << '.';
            }
            ss << suffix->fullPath();
        }
        return ss;
    }

    /**
     * Joins the given path and the given suffix by '.'.
     */
    std::string buildDottedPath(ParsedPathView pathView,
                                boost::optional<PathView> suffix = boost::none) const {
        return buildDottedPath(ParsedPath(pathView.begin(), pathView.end()), suffix);
    }

    /**
     * Returns true when the graph covers the entire pipeline.
     */
    bool isComplete() const {
        return _stages.size() == _container.size();
    }

    /**
     * Gets the stage node that represents the given DocumentSource in the graph.
     */
    StageId getStageId(const DocumentSource* ds) const {
        if (!ds) {
            tassert(13118101,
                    "Cannot resolve the end of the pipeline on a partially built dependency graph",
                    isComplete());
            return _stages.getLastId();
        }
        if (auto it = _dsToStageId.find(ds); it != _dsToStageId.end()) {
            return it->second;
        }
        tasserted(11937307,
                  fmt::format("Unknown DocumentSource {}", getUnknownDocumentSourceString(ds)));
    }

    /**
     * Gets the stage node that represents the stage before the given DocumentSource in the graph. A
     * nullptr denotes the position after last stage.
     */
    StageId getPreviousStageId(const DocumentSource* ds) const {
        auto stageId = getStageId(ds);
        if (ds) {
            if (stageId == StageId{0}) {
                // If this is the first stage, no previous stage exists.
                return StageId::none();
            }
            stageId.value--;
        }
        return stageId;
    }

    /**
     * Prints information about the DocumentSource 'ds'.
     * Handles the cases where 'ds' is not in the DocumentSourceContainer or not covered by the
     * graph.
     */
    std::string getUnknownDocumentSourceString(const DocumentSource* ds) const {
        int i = 0;
        for (auto it = _container.begin(); it != _container.end(); ++it, ++i) {
            if (it->get() == ds) {
                return fmt::format("{}:{}", ds->getSourceName(), i);
            }
        }
        return fmt::format("{} (not in container)", fmt::ptr(ds));
    }

    /**
     * Create graph nodes to represent the scope declared by the document source.
     */
    ScopeId processScope(const DocumentSourceInfo& ds, StageId stage, ScopeId parentScope) {
        using namespace mongo::document_transformation;
        const ScopeId scopeId = _scopes.getNextId();

        // If the stage modified any fields, we will declare a scope.
        // Otherwise, we will reuse the previous scope.
        bool hasDeclaredScope = false;
        // We delay creating the scope until the first operation we observe.
        auto maybeDeclareInheritedScope = [&]() {
            if (!hasDeclaredScope) {
                ScopeId exhaustiveScope =
                    parentScope ? _scopes[parentScope].exhaustiveScope : ScopeId::none();
                // Parent scope names are valid.
                declareScope(stage, exhaustiveScope, parentScope);
                hasDeclaredScope = true;
            }
        };

        document_transformation::describeTransformation(
            OverloadedVisitor{
                [&](const ReplaceRoot& op) {
                    // All paths might be modified. This scope does not inherit the parent scope
                    // fields. If 'isEmpty' is true (e.g. inclusion projection), any
                    // field not explicitly added is truly missing. Otherwise (e.g. $replaceRoot
                    // with expression), unknown fields may still exist.
                    declareScope(stage, /*exhaustiveScope=*/scopeId, ScopeId::none());
                    auto& missingField = _fields[_scopes[scopeId].missingField];
                    if (op.isEmpty()) {
                        updateMetadataForMissingValue(missingField.metadata);
                    } else if (ds.isSingleDocumentTransformation()) {
                        // The new root is produced entirely by the stage's expression and the stage
                        // emits no per-field operations (e.g. $replaceWith only emits ReplaceRoot).
                        // Attach the expression's dependencies to the missing field.
                        missingField.dependencies = _stages[stage].dependencies;
                    }
                    tassert(
                        11996201, "Did not expect ReplaceRoot in this position", !hasDeclaredScope);
                    hasDeclaredScope = true;
                },
                [&](const PreservePath& p) {
                    tassert(11996202, "Expected operation before PreservePath", hasDeclaredScope);
                    auto parsedPath = internPath(p.getPath());
                    auto policy = p.getPrefixPolicy();
                    // PreservePath was originally only used by {$project: {a: 1}}, which is
                    // kPreserveArraysAndOmitScalars. As such the code is not tested with any other
                    // policy, so keep a debug check to remind us to test the code. Not a tassert
                    // since it is not explicitly incorrect.
                    dassert(policy == ModifiedPrefixPolicy::kPreserveArraysAndOmitScalars);
                    includeField(DeclarationCursor{parsedPath, policy, scopeId});
                },
                [&](const ModifyPath& p) {
                    maybeDeclareInheritedScope();
                    auto parsedPath = internPath(p.getPath());
                    FieldMetadata metadata{};
                    boost::optional<Value> constant;
                    boost::intrusive_ptr<Expression> expr;
                    if (p.isRemoved()) {
                        updateMetadataForMissingValue(metadata);
                    } else {
                        metadata.canFieldBeArray = p.canLeafBeArray();
                        expr = p.getExpression();
                        if (auto* c = dynamic_cast<const ExpressionConstant*>(expr.get())) {
                            constant = c->getValue();
                            if (_budget) {
                                _budget->addToGraphSize(constant->getApproximateSize());
                            }
                        } else if (expr) {
                            // TODO(SERVER-139315): Record types of computed fields.
                            LOGV2_DEBUG(13985904,
                                        5,
                                        "Type of computed field is not inferred",
                                        "ns"_attr = _mainNss,
                                        "path"_attr = p.getPath(),
                                        "stage"_attr = formatStage(stage),
                                        "expression"_attr = redact(expr->serialize().toString()));
                        }
                    }
                    declareField(DeclarationCursor{parsedPath, p.getPrefixPolicy(), scopeId},
                                 metadata);
                    const FieldId leafFieldId = lastDeclaredField();
                    if (expr) {
                        processExpressionDependencies(
                            *expr, parentScope, _fields[leafFieldId].dependencies);
                    } else if (!p.isRemoved()) {
                        // If the modification is not determined by an expression, we cannot get
                        // more precise dependency information. The stage dependencies will
                        // always be a superset of any modified path dependencies, so we can use
                        // those. Example: {$unwind: '$x'}
                        _fields[leafFieldId].dependencies = _stages[stage].dependencies;
                    }
                    if (constant) {
                        setConstant(leafFieldId, *std::move(constant));
                    }
                },
                [&](const RenamePath& p) {
                    maybeDeclareInheritedScope();
                    auto parsedNewPath = internPath(p.getNewPath());

                    FieldMetadata metadata;
                    ParsedPath aliasCollectionPath;
                    boost::optional<Value> constant;

                    // The found field could be either:
                    // - exact field from parent scope
                    // - a shadowing field
                    // - the <missing> field from an exhaustive scope
                    // Example 1: [{$replaceWith: {}}, {$set: {a: "$b"}}]
                    // 'a' depends on the $replaceWith stage's <missing> field.
                    // Example 2: [{$set: {'b': 1}}, {$set: {a: '$b.c'}}]
                    // 'a' depends on 'b'
                    const auto oldPathMatch = lookupPath(_stages[stage].documentSource.get(),
                                                         p.getOldPath(),
                                                         internPath(p.getOldPath()));
                    const auto& prefix = oldPathMatch.prefix;
                    // The old path's field, or FieldId::none() for a collection field. Becomes
                    // the new field's dependency.
                    const auto [oldPathField, oldPathFieldType] = oldPathMatch.field;

                    switch (oldPathFieldType) {
                        case FieldMatchType::kExact: {
                            if (canPrefixContainArrays(prefix)) {
                                break;
                            }
                            // Track transitive alias. If the prefix contains arrays
                            // we skip this: canFieldBeArray is already true and any
                            // downstream alias resolution would also yield true.
                            if (auto* alias = getCollectionAlias(oldPathField)) {
                                aliasCollectionPath = *alias;
                            }
                            constant = getConstantForField(oldPathField);
                            break;
                        }
                        case FieldMatchType::kMissing: {
                            break;
                        }
                        case FieldMatchType::kShadowed: {
                            // The old path is shadowed: e.g., b.z where b has no
                            // embedded scope. Check if the shadowing field has an alias
                            // so we can resolve through it.
                            if (auto* alias = getCollectionAlias(oldPathField)) {
                                aliasCollectionPath = *alias;
                                auto suffix = oldPathMatch.parsedSuffix();
                                aliasCollectionPath.insert(
                                    aliasCollectionPath.end(), suffix.begin(), suffix.end());
                            }
                            // Walk the shadowing constant for the suffix when array-free.
                            if (!canPrefixContainArrays(prefix)) {
                                if (auto parent = getConstantForField(oldPathField)) {
                                    constant = walkConstant(*std::move(parent),
                                                            oldPathMatch.parsedSuffix());
                                }
                            }
                            break;
                        }
                        case FieldMatchType::kBaseDocument: {
                            // We represent all collection field references as FieldId::none(),
                            // without distinguishing between them.
                            aliasCollectionPath = oldPathMatch.parsedPath;
                            break;
                        }
                    }

                    // If the old path could have been an array before the rename, the new field can
                    // also be an array. Arrayness based on type information is determined later in
                    // `setType()`.
                    metadata.canFieldBeArray = canPathBeArrayFromFieldMetadata(oldPathMatch);

                    auto policy = p.getPrefixPolicy();
                    tassert(13925801,
                            "RenamePath only makes sense to be specified with a policy which "
                            "ensures the new path exists",
                            policy == ModifiedPrefixPolicy::kPreserveArraysAndCreateObjects ||
                                policy == ModifiedPrefixPolicy::kEnsureObjects);
                    // Each rename modifies the new field and depends on the previous field.
                    declareField(DeclarationCursor{parsedNewPath, policy, scopeId}, metadata);
                    const FieldId leafFieldId = lastDeclaredField();
                    dassert(lookupField(scopeId, parsedNewPath).fieldId == leafFieldId);
                    _fields[leafFieldId].dependencies.insert(oldPathField);

                    // Store old path for the rename.
                    _renames[leafFieldId] = std::string(p.getOldPath());
                    // Store alias for the leaf field of the new path.
                    if (!aliasCollectionPath.empty()) {
                        _collectionAliases[leafFieldId] = std::move(aliasCollectionPath);
                    }
                    if (constant) {
                        setConstant(leafFieldId, *std::move(constant));
                    }
                    if (feature_flags::gFeatureFlagQueryTypeInference.checkEnabled() &&
                        // Group stages pretend that '_id' renames a prior field, but in reality,
                        // it's not a simple rename. For instance, missing becomes null, and int(1)
                        // and long(1) share the same bucket. Hence we don't want type information
                        // to flow through group stages.
                        ds.isSingleDocumentTransformation()) {
                        setType(leafFieldId, getType(oldPathMatch));
                    }
                },
            },
            ds);

        // Special case: When this is the first stage and it did not modify anything,
        // we create a empty initial scope.
        if (!parentScope && !hasDeclaredScope) {
            maybeDeclareInheritedScope();
            return scopeId;
        }

        return hasDeclaredScope ? scopeId : parentScope;
    }

    /**
     * Creates graph nodes to represent the document source.
     */
    void processStage(boost::intrusive_ptr<DocumentSource> documentSource,
                      const DocumentSourceInfo& dsInfo) {
        auto* ds = documentSource.get();
        auto parentScopeId = _stages.empty() ? ScopeId::none() : _stages.back().scope;

        // Append the stage node before processing so its dependency set is populated in place.
        // The scopes are assigned once they are known.
        StageId stageId = _stages.append(Stage{std::move(documentSource), dsInfo.getType()});
        _dsToStageId[ds] = stageId;
        const auto usageBefore = _budget ? _budget->getUsage() : ts::TypeInferenceBudget::Usage{};
        if (_budget && dsInfo.getType() == StageType::kMatch) {
            const auto& match = *checked_cast<const DocumentSourceMatch*>(ds);
            _budget->addMatch(*match.getMatchExpression(), match.getQuery().objsize());
        }
        processStageDependencies(dsInfo, parentScopeId, _stages[stageId].dependencies);

        const auto nextNewScopeId = _scopes.getNextId();
        auto scopeId = processScope(dsInfo, stageId, parentScopeId);

        auto& stage = _stages[stageId];
        stage.scope = scopeId;
        stage.nextNewScope = nextNewScopeId;

        createSubpipelineGraph(ds, stageId);
        if (_budget) {
            _stages[stageId].typeInferenceUsage = _budget->getUsage() - usageBefore;
        }
    }

    bool isUnwindIndexClashingWithAsField(const DocumentSourceLookUp& lookup,
                                          const DocumentSourceUnwind& unwind) const {
        auto indexPath = unwind.indexPath();
        return indexPath.has_value() &&
            (lookup.getAsField().isPrefixOf(*indexPath) ||
             indexPath->isPrefixOf(lookup.getAsField()));
    }

    /**
     * Fills in metadata which describes how the DocumentSource exposes the subpipeline results.
     */
    void setSubpipelineMetadata(const DocumentSource* ds, SubpipelineInfo& info) {
        if (typeid(*ds) == typeid(DocumentSourceLookUp)) {
            const auto* lookup = checked_cast<const DocumentSourceLookUp*>(ds);
            if (const auto& unwind = lookup->getUnwindSource()) {
                if (isUnwindIndexClashingWithAsField(*lookup, *unwind)) {
                    // Users can set includeArrayIndex to overwrite the unwind path (why?) or be
                    // nested inside. Both cases we do not handle for now. The latter seems most
                    // tricky, since it modifies the unwound path.
                    // {$unwind: {path: "$docs", includeArrayIndex: "docs"}}
                    // {$unwind: {path: "$docs", includeArrayIndex: "docs.a"}}
                    info.kind = SubpipelineKind::kOther;
                    return;
                }
                info.embeddedOutputCanBeMissing = unwind->preserveNullAndEmptyArrays();
            }
            info.kind = SubpipelineKind::kEmbedded;
            info.embeddingPath = internPath(lookup->getAsField().fullPath());
        } else if (typeid(*ds) == typeid(DocumentSourceUnionWith)) {
            info.kind = SubpipelineKind::kUnion;
        }
    }

    /**
     * If the stage has a sub-pipeline (e.g. $lookup, $unionWith), builds a separate
     * DependencyGraph for it. Initialize the corresponding PathArrayness API with
     * canSecondaryCollPathBeArray().
     */
    void createSubpipelineGraph(DocumentSource* ds, StageId stageId) {
        auto* subPipeline = ds->getSubPipeline();
        if (!subPipeline) {
            return;
        }
        auto subExpCtx = ds->getSubpipelineExpCtx();
        tassert(12414601, "Expected to have subpipeline expression context", subExpCtx);
        const auto& subNss = subExpCtx->getNamespaceString();
        auto info = std::make_unique<SubpipelineInfo>();
        setSubpipelineMetadata(ds, *info);
        // Subpipeline graphs share the budget.
        info->graph = std::unique_ptr<DependencyGraph>{new DependencyGraph(std::make_unique<Impl>(
            *subPipeline, subPipeline->end(), subNss, _collectionMetadata, _metrics, _budget))};
        _subpipelineGraphs.push_back(std::move(info));
        _stages[stageId].subpipeline = _subpipelineGraphs.back().get();
    }

    /**
     * Populates 'out' with dependencies for a stage.
     */
    void processStageDependencies(const DocumentSourceInfo& dsInfo,
                                  ScopeId parentScope,
                                  FieldDependencies& out) {
        processPathDependencies(
            dsInfo.getPathDependencies(), dsInfo.dependsOnWholeDocument(), parentScope, out);
    }

    /**
     * Populates 'out' with dependencies for an expression.
     */
    void processExpressionDependencies(const Expression& expr,
                                       ScopeId parentScope,
                                       FieldDependencies& out) {
        DepsTracker depsTracker = expression::getDependencies(&expr);
        processPathDependencies(
            depsTracker.fields, depsTracker.needWholeDocument, parentScope, out);
    }

    /**
     * Populates 'out' with dependencies resolved from a set of paths. 'out' typically lives in a
     * graph node: resolving paths only reads existing nodes, so populating in place is safe.
     */
    void processPathDependencies(const OrderedPathSet& paths,
                                 bool dependsOnWholeDocument,
                                 ScopeId parentScope,
                                 FieldDependencies& out) {
        if (dependsOnWholeDocument) {
            out.setDependsOnWholeDocument();
            return;
        }
        if (paths.empty()) {
            return;
        }
        if (parentScope) {
            for (auto&& path : paths) {
                auto parsedPath = internPath(path);
                auto fieldId = lookupField(parentScope, parsedPath).fieldId;
                out.insert(fieldId);
            }
            return;
        }
        // Any dependency in the first stage is always a collection field.
        out.insert(FieldId::none());
    }

    /**
     * Controls how 'forEachFieldBreadthFirst' proceeds after visiting a field.
     */
    enum class FieldVisit {
        /// Keep traversing and descend into this field's subfields.
        kContinue,
        /// Keep traversing siblings but skip this field's subfields.
        kPrune,
        /// Stop the traversal entirely.
        kStop,
    };

    /**
     * Visits every known field in the scope in breadth-first order. The callback receives the
     * field, its ancestor fields, and its dotted path, and returns a 'FieldVisit'.
     */
    template <std::invocable<FieldId, const FieldList&, const ParsedPath&> Callback>
    void forEachFieldBreadthFirst(ScopeId scopeId, const Callback& cb) const {
        std::deque<std::tuple<ScopeId, ParsedPath, FieldList>> queue;
        queue.emplace_back(scopeId, ParsedPath{}, FieldList{});
        while (!queue.empty()) {
            auto [id, path, prefix] = std::move(queue.front());
            queue.pop_front();
            for (auto&& [nameId, fieldId] : _scopes[id].fields) {
                if (!fieldId) {
                    continue;
                }
                path.push_back(nameId);
                auto visit = cb(fieldId, prefix, path);
                if (visit == FieldVisit::kStop) {
                    return;
                }
                if (visit == FieldVisit::kContinue) {
                    if (auto embedded = _fields[fieldId].embeddedScope; embedded) {
                        prefix.push_back(fieldId);
                        queue.emplace_back(embedded, path, prefix);
                        prefix.pop_back();
                    }
                }
                path.pop_back();
            }
        }
    }

    /**
     * Truncates the graph so that it covers stages up to (excluding) 'newEndIt'.
     * Returns true if this was a valid truncation operation and 'newEndIt' points to a stage
     * covered in the graph already (or the first stage past the end).
     * If this function returns false, this should actually be a grow operation.
     */
    bool truncateIfValid(DocumentSourceContainer::const_iterator newEndIt) {
        if (!_stages.empty()) {
            auto lastStageIt = std::prev(newEndIt);
            if (*lastStageIt == _stages[_stages.getLastId()].documentSource) {
                // No-op if already the last stage.
                return true;
            }
            // Truncate if the stage is within the graph.
            if (auto it = _dsToStageId.find(lastStageIt->get()); it != _dsToStageId.end()) {
                truncate(it->second);
                if constexpr (kDebugBuild) {
                    verifyExactRange(_container.begin(), newEndIt);
                }
                return true;
            }
        }
        return false;
    }


    /**
     * Truncates the graph so that it covers stages up to (excluding) 'newEndIt'.
     */
    void truncate(StageId lastStage) {
        StageId invalidStage{lastStage.value + 1};
        invalidate(invalidStage);
    }

    /**
     * Grow the graph starting at the current last stage in the graph and processing stages up to
     * (excluding) 'newEndIt'.
     */
    void grow(DocumentSourceContainer::const_iterator newEndIt) {
        // Includes the build of subpipeline graphs, which share the budget.
        const bool wasBuilding = _budget && _budget->setBuilding(true);
        ScopeGuard restoreBuilding([&] {
            if (_budget) {
                _budget->setBuilding(wasBuilding);
            }
        });

        // Iterator to the next stage to process.
        DocumentSourceContainer::const_iterator it = [&]() {
            if (_stages.empty()) {
                return _container.begin();
            }
            // The last stage in the graph, after which we will be appending.
            const DocumentSource* lastStage = _stages[_stages.getLastId()].documentSource.get();
            // Walk back from maxStageIt to find the lastStage.
            auto it = std::prev(newEndIt);
            while (true) {
                if (*it == lastStage) {
                    // We need to start processing after this point.
                    return std::next(it);
                }
                if (it == _container.begin()) {
                    tasserted(12299003,
                              fmt::format("Cannot find intersection between current graph and the "
                                          "desired end stage {}",
                                          getUnknownDocumentSourceString(it->get())));
                }
                --it;
            }
        }();

        for (; it != newEndIt; ++it) {
            tassert(12299004, "Did not expect to reach the end", it != _container.end());
            DocumentSourceInfo dsInfo{**it};
            processStage(*it, dsInfo);
        }

        if constexpr (kDebugBuild) {
            verifyExactRange(_container.begin(), newEndIt);
        }
    }

    /**
     * Verify the graph precisely covers the given range [startIt, endIt).
     */
    void verifyExactRange(DocumentSourceContainer::const_iterator startIt,
                          DocumentSourceContainer::const_iterator endIt) const {
        auto rangeSize = std::distance(startIt, endIt);
        tassert(12503203,
                fmt::format("Graph size mismatch: range has {} stages but graph has {} "
                            "(complete pipeline has {})",
                            rangeSize,
                            _stages.getNextId().value,
                            _container.size()),
                rangeSize == _stages.getNextId().value);

        int stageId = 0;
        for (auto it = startIt; it != endIt; ++it, ++stageId) {
            const auto* actualPtr = _stages[StageId(stageId)].documentSource.get();
            const auto* expectedPtr = it->get();
            tassert(12299001,
                    fmt::format("Invalid graph post recompute() at index {} ({} {} != {} {})",
                                stageId,
                                actualPtr->getSourceName(),
                                fmt::ptr(actualPtr),
                                expectedPtr->getSourceName(),
                                fmt::ptr(expectedPtr)),
                    actualPtr == expectedPtr);
        }
    }

    /**
     * Find the lowest ID stage, scope and field nodes corresponding to the given stage.
     * These IDs can be used to determine the valid portion of a graph
     */
    std::tuple<ScopeId, FieldId> earliestDescendants(StageId stageId) const {
        tassert(12299005, "Expected a valid stage ID", stageId);
        if (stageId == StageId{0}) {
            return {ScopeId{0}, FieldId{0}};
        }

        ScopeId scopeId = _stages[stageId].nextNewScope;
        FieldId fieldId = scopeId == _scopes.getNextId()
            // No scope to invalidate so no fields to invalidate.
            ? _fields.getNextId()
            // Invalidate every field declared by or after the scope.
            : _scopes[scopeId].missingField;

        return {scopeId, fieldId};
    }

    /**
     * Invalidate the portion of the graph starting at invalidStage.
     */
    void invalidate(StageId invalidStage) {
        if (invalidStage == StageId{0} && _stages.empty()) {
            // Noop case.
            return;
        }

        // Invalidate all nodes originating from the given stage.
        auto [invalidScope, invalidField] = earliestDescendants(invalidStage);

        // Clean up constants, aliases and types for invalidated fields.
        absl::erase_if(_collectionAliases,
                       [invalidField](const auto& entry) { return entry.first >= invalidField; });
        absl::erase_if(_renames,
                       [invalidField](const auto& entry) { return entry.first >= invalidField; });
        absl::erase_if(_constants,
                       [invalidField](const auto& entry) { return entry.first >= invalidField; });
        absl::erase_if(_constantTypes,
                       [invalidField](const auto& entry) { return entry.first >= invalidField; });
        absl::erase_if(_types,
                       [invalidField](const auto& entry) { return entry.first >= invalidField; });

        // Clean up for invalidated stages.
        size_t subpipelinesToRemove = 0;
        for (auto sid = invalidStage; sid < _stages.getNextId(); sid.value++) {
            if (_budget) {
                _budget->refund(_stages[sid].typeInferenceUsage);
            }
            // Remove subpipeline graphs for invalidated stages (always at the tail of the vector).
            if (_stages[sid].subpipeline) {
                ++subpipelinesToRemove;
            }
            // Clean up DocumentSource to StageId mapping for affected stages.
            _dsToStageId.erase(_stages[sid].documentSource.get());
        }
        _subpipelineGraphs.resize(_subpipelineGraphs.size() - subpipelinesToRemove);

        _stages.eraseFrom(invalidStage);
        _scopes.eraseFrom(invalidScope);
        _fields.eraseFrom(invalidField);

        LOGV2_DEBUG(11937301,
                    5,
                    "Invalidated the dependency graph",
                    "invalidField"_attr = invalidField.value,
                    "invalidScope"_attr = invalidScope.value,
                    "invalidStage"_attr = invalidStage.value);
    }

    /**
     * Interns the path components and returns a list of string IDs.
     */
    ParsedPath internPath(PathView path) {
        ParsedPath vec;
        for (auto s : path.components()) {
            vec.push_back(_strings.intern({s.begin(), s.end()}));
        }
        return vec;
    }

    /**
     * Maps the path components to the interned strings.
     * Unknown components are replaced with NoStringId.
     */
    ParsedPath parsePath(PathView path) const {
        ParsedPath vec;
        for (auto s : path.components()) {
            auto id = _strings.lookup({s.begin(), s.end()});
            vec.push_back(id);
        }
        return vec;
    }

    // Stages map 1:1 to DocumentSources and are stored in the same order. If DocumentSource at
    // position 5 is modified, we invalidate stages from that index onwards.
    NodeContainer<Stage> _stages;

    // Scopes are referenced by stages. *Some* stages can declare a scope. Others inherit the scope
    // from the previous stage. Scopes are also appended at the end of the container. This means
    // that if stage N is erased and it declares a scope, we can erase all scopes past the scope
    // declared by the stage.
    NodeContainer<Scope> _scopes;

    // Fields referenced by scopes and are added in declaration order. That is, stages append fields
    // to the end. Each stage defines a "missing" field to start. If a scope is removed, we can
    // erase everything past the missing field for that scope.
    NodeContainer<Field> _fields;

    // String interning pool. Each entry is a path component.
    StringPool _strings;

    // Mapping between DocumentSource and StageId in the graph.
    absl::flat_hash_map<const DocumentSource*, StageId> _dsToStageId;

    // Maps a FieldId to the collection path it aliases (as interned StringPool IDs).
    // Only populated for fields created via RenamePath that reference collection fields
    // (directly or transitively through other aliases).
    absl::flat_hash_map<FieldId, ParsedPath> _collectionAliases;

    // Maps a FieldId created via RenamePath to the old path.
    absl::flat_hash_map<FieldId, std::string> _renames;

    // Side table of known constant Values, keyed by FieldId.
    absl::flat_hash_map<FieldId, Value> _constants;

    // Types of the constants, converted on first use since conversion is linear in their size.
    mutable absl::flat_hash_map<FieldId, Type> _constantTypes;

    // Side table of types inferred from $match predicates.
    absl::flat_hash_map<FieldId, Type> _types;

    // Owns the immediate subpipeline metadata for stages in this pipeline.
    std::vector<std::unique_ptr<SubpipelineInfo>> _subpipelineGraphs;

    // Reference to the complete pipeline.
    const DocumentSourceContainer& _container;
    // The namespace of the pipeline.
    NamespaceString _mainNss;
    // Provides access to the PathArrayness and SchemaType APIs.
    const CollectionMetadataAccessor _collectionMetadata;
    const std::shared_ptr<Metrics> _metrics;
    // Shared with the subpipeline graphs, or nullptr when type inference is unlimited.
    std::shared_ptr<ts::TypeInferenceBudget> _budget;
};

DependencyGraph::DependencyGraph(const DocumentSourceContainer& container,
                                 const NamespaceString& nss,
                                 CollectionMetadataAccessor collectionMetadata,
                                 std::shared_ptr<Metrics> metrics)
    : DependencyGraph(
          container, container.end(), nss, std::move(collectionMetadata), std::move(metrics)) {}

DependencyGraph::DependencyGraph(const DocumentSourceContainer& container,
                                 DocumentSourceContainer::const_iterator endIt,
                                 const NamespaceString& nss,
                                 CollectionMetadataAccessor collectionMetadata,
                                 std::shared_ptr<Metrics> metrics)
    : _impl(std::make_unique<Impl>(
          container, endIt, nss, std::move(collectionMetadata), std::move(metrics))) {}

DependencyGraph::DependencyGraph(std::unique_ptr<Impl> impl) : _impl(std::move(impl)) {}

DependencyGraph::~DependencyGraph() = default;
DependencyGraph::DependencyGraph(DependencyGraph&&) noexcept = default;
DependencyGraph& DependencyGraph::operator=(DependencyGraph&&) noexcept = default;

boost::intrusive_ptr<mongo::DocumentSource> DependencyGraph::getPrevModifyingStage(
    const DocumentSource* ds, PathView path) const {
    return _impl->getPrevModifyingStage(ds, path);
}

DeclaringStageResult DependencyGraph::getPrevModifyingStageIncludingSubpipelines_forTest(
    const DocumentSource* ds, PathView path) const {
    return _impl->getPrevModifyingStageIncludingSubpipelines(ds, path);
}

bool DependencyGraph::canPathBeArray(const DocumentSource* ds, PathView path) const {
    return _impl->canPathBeArray(ds, path);
}

boost::optional<Value> DependencyGraph::getConstant(const DocumentSource* ds, PathView path) const {
    return _impl->getConstant(ds, path);
}

ts::Type DependencyGraph::getType(const DocumentSource* ds, PathView path) const {
    return _impl->getType(ds, path);
}

ts::Type DependencyGraph::getPathType(const DocumentSource* ds, PathView path) const {
    return _impl->getPathType(ds, path);
}

ts::Type DependencyGraph::getType_forTest(const DocumentSource* ds, PathView path) const {
    return getType(ds, path);
}

std::vector<const DocumentSource*> DependencyGraph::getPossiblyNarrowingStages_forTest(
    const DocumentSource* ds, PathView path) const {
    std::vector<const DocumentSource*> result;
    _impl->forEachPossiblyNarrowingStage(ds, path, [&](const DocumentSourceMatch& match, StageId) {
        result.push_back(&match);
        return true;
    });
    return result;
}

const DependencyGraph* DependencyGraph::getSubpipelineGraph(const DocumentSource* ds) const {
    return _impl->getSubpipelineGraph(ds);
}

FieldOrigin DependencyGraph::resolveFieldOrigin(const DocumentSource* ds, PathView path) const {
    return _impl->resolveFieldOrigin(ds, path);
}

boost::optional<FieldPath> DependencyGraph::getBaseDocumentFieldAlias(
    const DocumentSource* ds, PathView baseDocumentPath) const {
    return _impl->getBaseDocumentFieldAlias(ds, baseDocumentPath);
}

OrderedPathSet DependencyGraph::getAllBaseDocumentFieldAliases_forTest(
    const DocumentSource* ds, PathView baseDocumentPath) const {
    return _impl->getAllBaseDocumentFieldAliases(ds, baseDocumentPath);
}

void DependencyGraph::recompute_forTest(
    boost::optional<DocumentSourceContainer::const_iterator> stageIt) {
    _impl->recompute(stageIt);
}

void DependencyGraph::resize(DocumentSourceContainer::const_iterator newEndIt) {
    _impl->resize(newEndIt);
}

const Metrics& DependencyGraph::getMetrics() const {
    return _impl->getMetrics();
}

const type_system::TypeInferenceBudget* DependencyGraph::getTypeInferenceBudget_forTest() const {
    return _impl->getTypeInferenceBudget();
}

BSONObj DependencyGraph::toBSON() const {
    return _impl->toBSON();
}

std::string DependencyGraph::toDebugString() const {
    auto bson = toBSON();
    return tojson(bson, ExtendedRelaxedV2_0_0, /*pretty=*/true);
}

std::vector<DeadField> DependencyGraph::getDeadFields() const {
    std::vector<DeadField> out;
    _impl->collectDeadFields(out);
    return out;
}

class DependencyGraph::Impl::Serializer {
public:
    Serializer(const DependencyGraph::Impl& graph) : _graph(graph) {}

    BSONObj serializeToBson() {
        BSONObjBuilder stagesBob;
        for (StageId stageId{0}; stageId < _graph._stages.getNextId(); stageId.value++) {
            serializeStage(stageId, stagesBob);
        }
        return stagesBob.obj();
    }

private:
    /**
     * Reassigns sequential "ordered" IDs.
     */
    template <typename T>
    class OrderedIdMap {
    public:
        using Id = TypedId<T>;
        using OrderedId = TypedId<OrderedIdMap<T>>;

        OrderedId get(Id id) const {
            if (!id) {
                return OrderedId::none();
            }
            auto [it, inserted] = _orderedIds.emplace(id, OrderedId{_nextFieldId});
            if (inserted) {
                ++_nextFieldId;
            }
            return it->second;
        }

    private:
        // 'getModifiedPaths()' reports renames in an non-deterministic order so we assign each
        // field a "normalized" ID after by sorting the fields within a scope.
        mutable Id::ValueType _nextFieldId{0};
        mutable absl::flat_hash_map<Id, OrderedId> _orderedIds;
    };

    using OrderedFieldId = OrderedIdMap<Field>::OrderedId;
    using OrderedFields = std::vector<std::pair<std::string, OrderedFieldId>>;

    std::vector<StringPool::Id> sortedStrings(std::vector<StringPool::Id> s) const {
        std::vector<StringPool::Id> results = std::move(s);
        std::sort(results.begin(), results.end(), [&](auto lhs, auto rhs) {
            return _graph._strings.get(lhs) < _graph._strings.get(rhs);
        });
        return results;
    }

    template <typename It>
    std::vector<StringPool::Id> getSortedStringKeys(It begin, It end) const {
        std::vector<StringPool::Id> result;
        for (; begin != end; ++begin) {
            result.push_back(begin->first);
        }
        return sortedStrings(result);
    }

    auto sortedFieldDeps(const FieldDependencies& fields) const {
        auto result = std::vector(fields.begin(), fields.end());
        std::sort(result.begin(), result.end(), [&](FieldId lhs, FieldId rhs) {
            return std::make_pair(resolveFieldName(lhs), _orderedFieldIds.get(lhs)) <
                std::make_pair(resolveFieldName(rhs), _orderedFieldIds.get(rhs));
        });
        return result;
    }

    void serializeStage(StageId stageId, BSONObjBuilder& bob) {
        const auto& stage = _graph._stages[stageId];
        BSONObjBuilder stageBob = bob.subobjStart(_graph.formatStage(stageId));
        serializeScope(stage.scope, stageBob);
        serializeDependencies(stage.dependencies, stageBob);
        if (stage.subpipeline) {
            stageBob.append("subpipelineGraph", stage.subpipeline->graph->toBSON());
        }
    }

    void serializeScope(ScopeId scopeId, BSONObjBuilder& bob) {
        const auto& scope = _graph._scopes[scopeId];
        auto scopeName = formatScope(scopeId);
        if (_visitedScopes.count(scopeId)) {
            bob.append(scopeName, scopeName);
        } else {
            _visitedScopes.insert(scopeId);
            BSONObjBuilder scopeBob = bob.subobjStart(scopeName);
            scopeBob.append("exhaustiveScope", formatScope(scope.exhaustiveScope));
            BSONObjBuilder fieldsBob = scopeBob.subobjStart("fields");
            {
                BSONObjBuilder fieldObj = fieldsBob.subobjStart(
                    fmt::format("<missing>:{}", _orderedFieldIds.get(scope.missingField).value));
                serializeField(scope.missingField, fieldObj);
            }

            // FieldMap doesn't guarantee any order. We need a stable order for golden testing.
            for (auto&& name : getSortedStringKeys(scope.fields.begin(), scope.fields.end())) {
                auto fieldId = scope.fields.at(name);
                auto scopeFieldName = formatField(_graph._strings.get(name), fieldId);
                if (fieldId < scope.missingField) {
                    // Field is inherited if the field ID is lower than the <missing> field of
                    // the scope.
                    fieldsBob.append(scopeFieldName, scopeFieldName);
                } else {
                    BSONObjBuilder fieldObj = fieldsBob.subobjStart(scopeFieldName);
                    serializeField(fieldId, fieldObj);
                }
            }
        }
    }

    void serializeField(FieldId fieldId, BSONObjBuilder& bob) {
        if (!fieldId) {
            bob.append("source", kBaseDocumentLabel);
            return;
        }
        const auto& field = _graph._fields[fieldId];
        auto fieldScopeName = formatScope(field.declaringScope);
        bob.append("declaringScope", fieldScopeName);
        if (field.embeddedScope) {
            serializeScope(field.embeddedScope, bob);
        }
        if (!field.metadata.isDefault()) {
            serializeMetadata(fieldId, field.metadata, bob);
        }
        if (auto* alias = _graph.getCollectionAlias(fieldId)) {
            bob.append("collectionAlias", _graph.buildDottedPath(*alias));
        }
        serializeDependencies(field.dependencies, bob);
    }

    void serializeMetadata(FieldId fieldId, const FieldMetadata& metadata, BSONObjBuilder& bob) {
        BSONObjBuilder metaBuilder = bob.subobjStart("metadata");
        if (!metadata.canFieldBeArray) {
            metaBuilder.append("array", false);
        }
        if (metadata.knownToBeMissing) {
            metaBuilder.append("missing", true);
        }
        if (auto constant = _graph.getConstantForField(fieldId)) {
            constant->addToBsonObj(&metaBuilder, "constant");
        }
    }

    void serializeDependencies(const FieldDependencies& deps, BSONObjBuilder& bob) {
        if (deps.dependsOnWholeDocument()) {
            bob.append("dependencies", "<all>");
            return;
        }
        BSONArrayBuilder depsBuilder = bob.subarrayStart("dependencies");
        for (auto depFieldId : sortedFieldDeps(deps)) {
            depsBuilder.append(formatField(depFieldId));
        }
    }

    std::string formatScope(ScopeId scopeId) const {
        return fmt::format("scope:{}", _orderedScopeIds.get(scopeId).value);
    }

    std::string formatField(std::string_view name, FieldId fieldId) const {
        return fmt::format("{}:{}", name, _orderedFieldIds.get(fieldId).value);
    }

    std::string formatField(FieldId fieldId) const {
        return formatField(resolveFieldName(fieldId), fieldId);
    }

    std::string resolveFieldName(FieldId fieldId) const {
        if (!fieldId) {
            return std::string{kBaseDocumentLabel};
        }
        const auto& field = _graph._fields[fieldId];
        // The field doesn't know the field name. We need to find the name from the declaring scope,
        // which contains a mapping from field name to field id.
        const auto& fieldMap = _graph._scopes[field.declaringScope].fields;
        auto fieldIt = std::find_if(fieldMap.begin(), fieldMap.end(), [fieldId](const auto& p) {
            return p.second == fieldId;
        });
        if (fieldIt == fieldMap.end() &&
            _graph._scopes[field.declaringScope].missingField == fieldId) {
            return "<missing>";
        }
        tassert(11937309, "Cannot find field in parent scope", fieldIt != fieldMap.end());
        return std::string{_graph._strings.get(fieldIt->first)};
    }

    const DependencyGraph::Impl& _graph;
    absl::flat_hash_set<ScopeId> _visitedScopes;
    OrderedIdMap<Field> _orderedFieldIds;
    OrderedIdMap<Scope> _orderedScopeIds;
};

BSONObj DependencyGraph::Impl::toBSON() const {
    Serializer serializer{*this};
    return serializer.serializeToBson();
}

DependencyGraphContext::DependencyGraphContext(ExpressionContext& expCtx,
                                               DocumentSourceContainer& container)
    : _expCtx(expCtx), _container(container) {}

std::unique_ptr<DependencyGraph> DependencyGraphContext::createGraph(
    DocumentSourceContainer::const_iterator endIt) const {
    return std::make_unique<DependencyGraph>(
        _container, endIt, _expCtx.getNamespaceString(), CollectionMetadataAccessor{_expCtx});
}

const DependencyGraph& DependencyGraphContext::getGraph(
    boost::optional<DocumentSourceContainer::const_iterator> maxStageIt) const {
    // Convert inclusive maxStageIt to an exclusive end iterator.
    auto endIt = maxStageIt.value_or(_container.end());
    if (endIt != _container.end()) {
        ++endIt;
    }
    if (!_graph) {
        _graph = createGraph(endIt);
    } else {
        _graph->resize(endIt);
    }
    return *_graph;
}

void DependencyGraphContext::invalidateFrom(DocumentSourceContainer::const_iterator startIt) {
    if (!_graph) {
        return;
    }
    // Invalidation is implemented as a resize. Since startIt is the earliest affected stage,
    // it is sufficient to truncate the graph just before it.
    _graph->resize(startIt);
}

}  // namespace mongo::pipeline::dependency_graph
