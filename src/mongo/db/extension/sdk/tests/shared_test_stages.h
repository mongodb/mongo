// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0
#pragma once
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/extension/host/aggregation_stage/parse_node.h"
#include "mongo/db/extension/host_connector/adapter/query_execution_context_adapter.h"
#include "mongo/db/extension/sdk/aggregation_stage.h"
#include "mongo/db/extension/sdk/distributed_plan_logic.h"
#include "mongo/db/extension/sdk/dpl_array_container.h"
#include "mongo/db/extension/sdk/get_next_result.h"
#include "mongo/db/extension/sdk/host_services.h"
#include "mongo/db/extension/sdk/query_shape_opts_handle.h"
#include "mongo/db/extension/sdk/tests/fruits_test_stage.h"
#include "mongo/db/extension/sdk/tests/transform_test_stages.h"
#include "mongo/db/extension/shared/byte_buf_utils.h"
#include "mongo/db/extension/shared/handle/aggregation_stage/executable_agg_stage.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/modules.h"

#include <string_view>

namespace mongo::extension::sdk {
inline std::string_view stringViewToStringData(std::string_view sv) {
    return std::string_view{sv.data(), sv.size()};
}
}  // namespace mongo::extension::sdk

namespace mongo::extension::sdk::shared_test_stages {

/**
 * Test scaffolding for the Aggregation Extension SDK.
 *
 * Provides aggregation stages and their companion types used by unit tests
 * to exercise the SDK/host plumbing end to end.
 */

/**
 * =========================================================
 * General execution-related stages testing
 * =========================================================
 */

class ValidExtensionExecAggStage : public extension::sdk::ExecAggStageSource {
public:
    ValidExtensionExecAggStage(std::string_view name, BSONObj arguments)
        : sdk::ExecAggStageSource(name) {}

    extension::ExtensionGetNextResult getNext(const sdk::QueryExecutionContextHandle& execCtx,
                                              ::MongoExtensionExecAggStage* execStage) override {
        if (_documentsWithMetadata.empty()) {
            return extension::ExtensionGetNextResult::eof();
        }
        if (_documentsWithMetadata.size() == 2) {
            // The result at the front of the queue is removed so that the size doesn't stay at 2.
            // This needs to be done so that the EOF case can be tested. Note that the behavior of
            // removing from the results queue for a "pause execution" state does not accurately
            // represent a "paused execution" state in a getNext() function.
            _documentsWithMetadata.pop_front();
            return extension::ExtensionGetNextResult::pauseExecution();
        } else {
            // We need to return the result as a ByteBuf, since we are popping results off our
            // results deque.
            auto result = extension::ExtensionGetNextResult::advanced(
                makeExtensionBSONObjAsByteBuf(_documentsWithMetadata.front().first),
                makeExtensionBSONObjAsByteBuf(_documentsWithMetadata.front().second));
            _documentsWithMetadata.pop_front();
            return result;
        }
    }

    void open() override {}

    void reopen() override {}

    void close() override {}

    BSONObj explain(const QueryExecutionContextHandle&,
                    ::MongoExtensionExplainVerbosity verbosity) const override {
        return BSON("execField" << "execMetric" << "verbosity" << verbosity);
    }

    static inline std::unique_ptr<sdk::ExecAggStageSource> make() {
        return std::make_unique<ValidExtensionExecAggStage>(kTransformName, BSONObj());
    }

private:
    std::deque<std::pair<BSONObj, BSONObj>> _documentsWithMetadata = {
        {BSON("meow" << "adithi"), BSON("$searchScore" << 1.0)},
        {BSON("meow" << "josh"), BSON("$vectorSearchScore" << 1.5)},
        {BSON("meow" << "cedric"), BSON("$textScore" << 2.0)}};
};

class TestLogicalStageCompile : public sdk::TestLogicalStage<ValidExtensionExecAggStage> {
public:
    static constexpr std::string_view kStageName = "$testCompile";
    static constexpr std::string_view kStageSpec = "mongodb";

    TestLogicalStageCompile() : TestLogicalStage(kStageName, BSON(kStageSpec << "")) {}

    std::unique_ptr<extension::sdk::LogicalAggStage> clone() const override {
        return make();
    }

    static inline std::unique_ptr<extension::sdk::LogicalAggStage> make() {
        return std::make_unique<TestLogicalStageCompile>();
    }
};

/**
 * =========================================================
 * Expansion-related testing to test expansion (including
 * recursive) into extension-allocated and host-allocated
 * parse/ast nodes.
 * =========================================================
 */
// char arrays (rather than std::string_view) so they can be used as TestStageDescriptor's
// StringLiteral template parameter.
constexpr char kExpandToExtAstName[] = "$expandToExtAst";
constexpr char kExpandToExtParseName[] = "$expandToExtParse";
constexpr char kExpandToHostParseName[] = "$expandToHostParse";
constexpr char kExpandToHostAstName[] = "$expandToHostAst";
constexpr char kExpandToMixedName[] = "$expandToMixed";

static const BSONObj kMatchSpec = BSON("$match" << BSON("a" << 1));
static const BSONObj kIdLookupSpec = BSON("$_internalSearchIdLookup" << BSONObj());

class ExpandToExtAstParseNode : public sdk::AggStageParseNode {
public:
    ExpandToExtAstParseNode() : sdk::AggStageParseNode(kExpandToExtAstName) {}

    static constexpr size_t kExpansionSize = 1;

    size_t getExpandedSize() const override {
        return kExpansionSize;
    }

    std::vector<VariantNodeHandle> expand() const override {
        std::vector<VariantNodeHandle> expanded;
        expanded.reserve(kExpansionSize);
        expanded.emplace_back(sdk::makeNegotiatedHandle<AggStageAstNodeHandle>(
            new sdk::ExtensionAggStageAstNodeAdapter(
                std::make_unique<TransformAggStageAstNode>())));
        return expanded;
    }

    BSONObj getQueryShape(const QueryShapeOptsHandle& ctx) const override {
        return BSONObj();
    }

    std::unique_ptr<sdk::AggStageParseNode> clone() const override {
        return std::make_unique<ExpandToExtAstParseNode>();
    }

    static inline std::unique_ptr<sdk::AggStageParseNode> make() {
        return std::make_unique<shared_test_stages::FruitsAsDocumentsParseNode>(kExpandToExtAstName,
                                                                                BSONObj());
    }
};

class ExpandToExtAstDescriptor
    : public sdk::TestStageDescriptor<kExpandToExtAstName, ExpandToExtAstParseNode> {
public:
    static inline std::unique_ptr<sdk::AggStageDescriptor> make() {
        return std::make_unique<ExpandToExtAstDescriptor>();
    }
};

class ExpandToExtParseParseNode : public sdk::AggStageParseNode {
public:
    static int expandCalls;
    static constexpr size_t kExpansionSize = 1;

    ExpandToExtParseParseNode() : sdk::AggStageParseNode(kExpandToExtParseName) {}

    size_t getExpandedSize() const override {
        return 1;
    }

    std::vector<VariantNodeHandle> expand() const override {
        ++expandCalls;
        std::vector<VariantNodeHandle> out;
        out.reserve(kExpansionSize);
        out.emplace_back(sdk::makeNegotiatedHandle<AggStageParseNodeHandle>(
            new sdk::ExtensionAggStageParseNodeAdapter(
                std::make_unique<TransformAggStageParseNode>())));
        return out;
    }

    BSONObj getQueryShape(const QueryShapeOptsHandle&) const override {
        return BSONObj();
    }

    std::unique_ptr<sdk::AggStageParseNode> clone() const override {
        return std::make_unique<ExpandToExtParseParseNode>();
    }
};

inline int ExpandToExtParseParseNode::expandCalls = 0;

class ExpandToExtParseDescriptor
    : public sdk::TestStageDescriptor<kExpandToExtParseName, ExpandToExtParseParseNode> {
public:
    static inline std::unique_ptr<sdk::AggStageDescriptor> make() {
        return std::make_unique<ExpandToExtParseDescriptor>();
    }
};


class TransformHostParseNode : public host::AggStageParseNode {
public:
    static inline std::unique_ptr<host::AggStageParseNode> make(BSONObj spec) {
        return std::make_unique<TransformHostParseNode>(spec);
    }
};

class ExpandToHostParseParseNode : public sdk::AggStageParseNode {
public:
    ExpandToHostParseParseNode() : sdk::AggStageParseNode(kExpandToHostParseName) {}

    static constexpr size_t kExpansionSize = 1;

    size_t getExpandedSize() const override {
        return kExpansionSize;
    }

    std::vector<VariantNodeHandle> expand() const override {
        std::vector<VariantNodeHandle> out;
        out.reserve(kExpansionSize);
        out.emplace_back(sdk::makeNegotiatedHandle<AggStageParseNodeHandle>(
            new host::HostAggStageParseNodeAdapter(TransformHostParseNode::make(kMatchSpec),
                                                   sdk::negotiatedCapabilityVersion())));
        return out;
    }

    BSONObj getQueryShape(const QueryShapeOptsHandle&) const override {
        return BSONObj();
    }

    std::unique_ptr<sdk::AggStageParseNode> clone() const override {
        return std::make_unique<ExpandToHostParseParseNode>();
    }
};

class ExpandToHostParseDescriptor
    : public sdk::TestStageDescriptor<kExpandToHostParseName, ExpandToHostParseParseNode> {
public:
    static inline std::unique_ptr<sdk::AggStageDescriptor> make() {
        return std::make_unique<ExpandToHostParseDescriptor>();
    }
};

class ExpandToHostAstParseNode : public sdk::AggStageParseNode {
public:
    ExpandToHostAstParseNode() : sdk::AggStageParseNode(kExpandToHostAstName) {}

    static constexpr size_t kExpansionSize = 1;

    size_t getExpandedSize() const override {
        return kExpansionSize;
    }

    std::vector<VariantNodeHandle> expand() const override {
        std::vector<VariantNodeHandle> out;
        out.reserve(kExpansionSize);
        out.emplace_back(
            extension::sdk::HostServicesAPI::getInstance()->createIdLookup(kIdLookupSpec));
        return out;
    }

    BSONObj getQueryShape(const QueryShapeOptsHandle&) const override {
        return BSONObj();
    }

    std::unique_ptr<sdk::AggStageParseNode> clone() const override {
        return std::make_unique<ExpandToHostAstParseNode>();
    }

    static inline std::unique_ptr<sdk::AggStageParseNode> make() {
        return std::make_unique<ExpandToHostAstParseNode>();
    }
};

class ExpandToHostAstDescriptor
    : public sdk::TestStageDescriptor<kExpandToHostAstName, ExpandToHostAstParseNode> {
public:
    static inline std::unique_ptr<sdk::AggStageDescriptor> make() {
        return std::make_unique<ExpandToHostAstDescriptor>();
    }
};

class ExpandToMixedParseNode : public sdk::AggStageParseNode {
public:
    ExpandToMixedParseNode() : sdk::AggStageParseNode(kExpandToMixedName) {}

    static constexpr size_t kExpansionSize = 4;

    size_t getExpandedSize() const override {
        return kExpansionSize;
    }

    std::vector<VariantNodeHandle> expand() const override {
        std::vector<VariantNodeHandle> out;
        out.reserve(kExpansionSize);
        out.emplace_back(sdk::makeNegotiatedHandle<AggStageAstNodeHandle>(
            new sdk::ExtensionAggStageAstNodeAdapter(
                std::make_unique<TransformAggStageAstNode>())));
        out.emplace_back(sdk::makeNegotiatedHandle<AggStageParseNodeHandle>(
            new sdk::ExtensionAggStageParseNodeAdapter(
                std::make_unique<TransformAggStageParseNode>())));
        out.emplace_back(sdk::makeNegotiatedHandle<AggStageParseNodeHandle>(
            new host::HostAggStageParseNodeAdapter(TransformHostParseNode::make(kMatchSpec),
                                                   sdk::negotiatedCapabilityVersion())));
        out.emplace_back(
            extension::sdk::HostServicesAPI::getInstance()->createIdLookup(kIdLookupSpec));
        return out;
    }

    BSONObj getQueryShape(const QueryShapeOptsHandle&) const override {
        return BSONObj();
    }

    std::unique_ptr<sdk::AggStageParseNode> clone() const override {
        return std::make_unique<ExpandToMixedParseNode>();
    }
};

class ExpandToMixedDescriptor
    : public sdk::TestStageDescriptor<kExpandToMixedName, ExpandToMixedParseNode> {
public:
    static inline std::unique_ptr<sdk::AggStageDescriptor> make() {
        return std::make_unique<ExpandToMixedDescriptor>();
    }
};

constexpr char kTopName[] = "$top";
constexpr char kMidAName[] = "$midA";
constexpr char kMidBName[] = "$midB";
static constexpr std::string_view kLeafAName = "$leafA";
static constexpr std::string_view kLeafBName = "$leafB";
static constexpr std::string_view kLeafCName = "$leafC";
static constexpr std::string_view kLeafDName = "$leafD";

/**
 * Leaf ast node for the nested-expansion stages below. The only thing that distinguishes one leaf
 * from another is its name (the tests assert on the post-expansion leaf names), so a single
 * name-parameterized class covers all of them. Promotes to a default TransformLogicalAggStage.
 */
class LeafAstNode : public sdk::AggStageAstNode {
public:
    explicit LeafAstNode(std::string_view name) : sdk::AggStageAstNode(name) {}
    std::unique_ptr<sdk::LogicalAggStage> promote(
        const ::MongoExtensionCatalogContext& catalogContext) const override {
        return std::make_unique<TransformLogicalAggStage>();
    }
    std::unique_ptr<sdk::AggStageAstNode> clone() const override {
        return std::make_unique<LeafAstNode>(getName());
    }
};

class MidAParseNode : public sdk::AggStageParseNode {
public:
    MidAParseNode() : sdk::AggStageParseNode(kMidAName) {}
    static constexpr size_t kExpansionSize = 2;
    size_t getExpandedSize() const override {
        return kExpansionSize;
    }
    std::vector<VariantNodeHandle> expand() const override {
        std::vector<VariantNodeHandle> out;
        out.reserve(kExpansionSize);
        out.emplace_back(sdk::makeNegotiatedHandle<AggStageAstNodeHandle>(
            new sdk::ExtensionAggStageAstNodeAdapter(std::make_unique<LeafAstNode>(kLeafAName))));
        out.emplace_back(sdk::makeNegotiatedHandle<AggStageAstNodeHandle>(
            new sdk::ExtensionAggStageAstNodeAdapter(std::make_unique<LeafAstNode>(kLeafBName))));
        return out;
    }
    BSONObj getQueryShape(const QueryShapeOptsHandle&) const override {
        return {};
    }
    std::unique_ptr<sdk::AggStageParseNode> clone() const override {
        return std::make_unique<MidAParseNode>();
    }
};

class MidADescriptor : public sdk::TestStageDescriptor<kMidAName, MidAParseNode> {
public:
    static inline std::unique_ptr<sdk::AggStageDescriptor> make() {
        return std::make_unique<MidADescriptor>();
    }
};

class MidBParseNode : public sdk::AggStageParseNode {
public:
    MidBParseNode() : sdk::AggStageParseNode(kMidBName) {}
    static constexpr size_t kExpansionSize = 2;
    size_t getExpandedSize() const override {
        return kExpansionSize;
    }
    std::vector<VariantNodeHandle> expand() const override {
        std::vector<VariantNodeHandle> out;
        out.reserve(kExpansionSize);
        out.emplace_back(sdk::makeNegotiatedHandle<AggStageAstNodeHandle>(
            new sdk::ExtensionAggStageAstNodeAdapter(std::make_unique<LeafAstNode>(kLeafCName))));
        out.emplace_back(sdk::makeNegotiatedHandle<AggStageAstNodeHandle>(
            new sdk::ExtensionAggStageAstNodeAdapter(std::make_unique<LeafAstNode>(kLeafDName))));
        return out;
    }
    BSONObj getQueryShape(const QueryShapeOptsHandle&) const override {
        return {};
    }
    std::unique_ptr<sdk::AggStageParseNode> clone() const override {
        return std::make_unique<MidBParseNode>();
    }
};

class MidBDescriptor : public sdk::TestStageDescriptor<kMidBName, MidBParseNode> {
public:
    static inline std::unique_ptr<sdk::AggStageDescriptor> make() {
        return std::make_unique<MidBDescriptor>();
    }
};

class TopParseNode : public sdk::AggStageParseNode {
public:
    TopParseNode() : sdk::AggStageParseNode(kTopName) {}
    static constexpr size_t kExpansionSize = 2;
    size_t getExpandedSize() const override {
        return kExpansionSize;
    }
    std::vector<VariantNodeHandle> expand() const override {
        std::vector<VariantNodeHandle> out;
        out.reserve(kExpansionSize);
        out.emplace_back(sdk::makeNegotiatedHandle<AggStageParseNodeHandle>(
            new sdk::ExtensionAggStageParseNodeAdapter(std::make_unique<MidAParseNode>())));
        out.emplace_back(sdk::makeNegotiatedHandle<AggStageParseNodeHandle>(
            new sdk::ExtensionAggStageParseNodeAdapter(std::make_unique<MidBParseNode>())));
        return out;
    }
    BSONObj getQueryShape(const QueryShapeOptsHandle&) const override {
        return {};
    }
    std::unique_ptr<sdk::AggStageParseNode> clone() const override {
        return std::make_unique<TopParseNode>();
    }
};

class TopDescriptor : public sdk::TestStageDescriptor<kTopName, TopParseNode> {
public:
    static inline std::unique_ptr<sdk::AggStageDescriptor> make() {
        return std::make_unique<TopDescriptor>();
    }
};

/**
 * =========================================================
 * Stage Constraints-related testing
 * =========================================================
 */
class CustomPropertiesAstNode : public sdk::TestAstNode<TransformLogicalAggStage> {
public:
    CustomPropertiesAstNode(BSONObj properties)
        : sdk::TestAstNode<TransformLogicalAggStage>("$customProperties", BSONObj()),
          _properties(properties.getOwned()) {}

    BSONObj getProperties() const override {
        return _properties;
    }

    std::unique_ptr<sdk::AggStageAstNode> clone() const override {
        return std::make_unique<CustomPropertiesAstNode>(_properties);
    }

protected:
    BSONObj _properties;
};

/**
 * A LogicalAggStage that overrides getDocsNeededBounds() with a configurable BSON return value.
 * Used to test the DocsNeededBounds visitor.
 */
class CustomBoundsLogicalAggStage : public TransformLogicalAggStage {
public:
    CustomBoundsLogicalAggStage(BSONObj boundsInfo)
        : TransformLogicalAggStage(), _boundsInfo(boundsInfo.getOwned()) {}

    BSONObj getDocsNeededBounds() const override {
        return _boundsInfo;
    }

    std::unique_ptr<sdk::LogicalAggStage> clone() const override {
        return std::make_unique<CustomBoundsLogicalAggStage>(_boundsInfo);
    }

private:
    BSONObj _boundsInfo;
};

/**
 * An AstNode that creates a CustomBoundsLogicalAggStage with configurable bounds.
 * Also accepts custom static properties for non-bounds-related testing.
 */
class CustomBoundsAstNode : public sdk::AggStageAstNode {
public:
    CustomBoundsAstNode(BSONObj properties, BSONObj boundsInfo)
        : sdk::AggStageAstNode("$customBounds"),
          _properties(properties.getOwned()),
          _boundsInfo(boundsInfo.getOwned()) {}

    BSONObj getProperties() const override {
        return _properties;
    }

    std::unique_ptr<sdk::LogicalAggStage> promote(
        const ::MongoExtensionCatalogContext& catalogContext) const override {
        return std::make_unique<CustomBoundsLogicalAggStage>(_boundsInfo);
    }

    std::unique_ptr<sdk::AggStageAstNode> clone() const override {
        return std::make_unique<CustomBoundsAstNode>(_properties, _boundsInfo);
    }

private:
    BSONObj _properties;
    BSONObj _boundsInfo;
};

static constexpr std::string_view kSearchLikeSourceStageName = "$searchLikeSource";

class SearchLikeSourceAggStageAstNode : public sdk::TestAstNode<TransformLogicalAggStage> {
public:
    SearchLikeSourceAggStageAstNode()
        : sdk::TestAstNode<TransformLogicalAggStage>(kSearchLikeSourceStageName, BSONObj()) {}

    BSONObj getProperties() const override {
        return BSON("requiresInputDocSource"
                    << false << "position" << "first" << "hostType"
                    << "targetedShards"
                    << "requiredMetadataFields" << BSON_ARRAY("score") << "providedMetadataFields"
                    << BSON_ARRAY("searchHighlights") << "preservesUpstreamMetadata" << false);
    }

    MongoExtensionFirstStageViewApplicationPolicy getFirstStageViewApplicationPolicy()
        const override {
        return MongoExtensionFirstStageViewApplicationPolicy::kDoNothing;
    }

    std::unique_ptr<sdk::AggStageAstNode> clone() const override {
        return std::make_unique<SearchLikeSourceAggStageAstNode>();
    }

    static inline std::unique_ptr<sdk::AggStageAstNode> make() {
        return std::make_unique<SearchLikeSourceAggStageAstNode>();
    }
};

class SearchLikeSourceWithPreserveUpstreamMetadataAstNode : public SearchLikeSourceAggStageAstNode {
public:
    BSONObj getProperties() const override {
        return BSON("requiresInputDocSource"
                    << false << "position" << "first" << "hostType"
                    << "targetedShards"
                    << "requiredMetadataFields" << BSON_ARRAY("score") << "providedMetadataFields"
                    << BSON_ARRAY("searchHighlights") << "preservesUpstreamMetadata" << true);
    }

    std::unique_ptr<sdk::AggStageAstNode> clone() const override {
        return std::make_unique<SearchLikeSourceWithPreserveUpstreamMetadataAstNode>();
    }

    static std::unique_ptr<sdk::AggStageAstNode> make() {
        return std::make_unique<SearchLikeSourceWithPreserveUpstreamMetadataAstNode>();
    }
};

class SearchLikeSourceWithInvalidRequiredMetadataFieldAstNode
    : public SearchLikeSourceAggStageAstNode {
public:
    BSONObj getProperties() const override {
        return BSON("requiresInputDocSource"
                    << false << "position" << "first" << "hostType"
                    << "targetedShards"
                    << "requiredMetadataFields" << BSON_ARRAY("customSearchScore")
                    << "providedMetadataFields" << BSON_ARRAY("searchScore" << "searchHighlights"));
    }

    std::unique_ptr<sdk::AggStageAstNode> clone() const override {
        return std::make_unique<SearchLikeSourceWithPreserveUpstreamMetadataAstNode>();
    }

    static std::unique_ptr<sdk::AggStageAstNode> make() {
        return std::make_unique<SearchLikeSourceWithInvalidRequiredMetadataFieldAstNode>();
    }
};

class SearchLikeSourceWithInvalidProvidedMetadataFieldAstNode
    : public SearchLikeSourceAggStageAstNode {
public:
    BSONObj getProperties() const override {
        return BSON("requiresInputDocSource"
                    << false << "position" << "first" << "hostType"
                    << "targetedShards"
                    << "requiredMetadataFields" << BSON_ARRAY("searchScore")
                    << "providedMetadataFields"
                    << BSON_ARRAY("customSearchScore" << "searchHighlights"));
    }

    std::unique_ptr<sdk::AggStageAstNode> clone() const override {
        return std::make_unique<SearchLikeSourceWithInvalidProvidedMetadataFieldAstNode>();
    }

    static std::unique_ptr<sdk::AggStageAstNode> make() {
        return std::make_unique<SearchLikeSourceWithInvalidProvidedMetadataFieldAstNode>();
    }
};

/**
 * =========================================================
 * Desugaring-related testing
 * =========================================================
 */
static constexpr std::string_view kDesugarToEmptyName = "$desugarToEmpty";
static constexpr std::string_view kCountingName = "$counting";
static constexpr std::string_view kNestedDesugaringName = "$nestedDesugaring";
static constexpr std::string_view kGetExpandedSizeLessName =
    "$getExpandedSizeLessThanActualExpansionSize";
static constexpr std::string_view kGetExpandedSizeGreaterName =
    "$getExpandedSizeGreaterThanActualExpansionSize";
static constexpr std::string_view kExpandToHostName = "$expandToHost";

class DesugarToEmptyParseNode : public sdk::AggStageParseNode {
public:
    DesugarToEmptyParseNode() : sdk::AggStageParseNode(kDesugarToEmptyName) {}

    size_t getExpandedSize() const override {
        return 0;
    }

    std::vector<VariantNodeHandle> expand() const override {
        return {};
    }

    BSONObj getQueryShape(const QueryShapeOptsHandle& ctx) const override {
        return BSONObj();
    }

    std::unique_ptr<sdk::AggStageParseNode> clone() const override {
        return std::make_unique<DesugarToEmptyParseNode>();
    }

    static inline std::unique_ptr<sdk::AggStageParseNode> make() {
        return std::make_unique<DesugarToEmptyParseNode>();
    }
};

class CountingAst final : public sdk::TestAstNode<TransformLogicalAggStage> {
public:
    static int alive;

    CountingAst() : TestAstNode(kCountingName, BSONObj()) {
        ++alive;
    }

    ~CountingAst() override {
        --alive;
    }

    std::unique_ptr<sdk::AggStageAstNode> clone() const override {
        return std::make_unique<CountingAst>();
    }

    static inline std::unique_ptr<sdk::AggStageAstNode> make() {
        return std::make_unique<CountingAst>();
    }
};

class CountingParse final : public sdk::AggStageParseNode {
public:
    static constexpr size_t kExpansionSize = 1;
    static int alive;

    CountingParse() : sdk::AggStageParseNode(kCountingName) {
        ++alive;
    }

    ~CountingParse() override {
        --alive;
    }

    size_t getExpandedSize() const override {
        return kExpansionSize;
    }

    std::vector<VariantNodeHandle> expand() const override {
        std::vector<VariantNodeHandle> expanded;
        expanded.reserve(kExpansionSize);
        expanded.emplace_back(sdk::makeNegotiatedHandle<AggStageAstNodeHandle>(
            new sdk::ExtensionAggStageAstNodeAdapter(CountingAst::make())));
        return expanded;
    }

    BSONObj getQueryShape(const QueryShapeOptsHandle& ctx) const override {
        return BSONObj();
    }

    std::unique_ptr<sdk::AggStageParseNode> clone() const override {
        return std::make_unique<CountingParse>();
    }

    static inline std::unique_ptr<sdk::AggStageParseNode> make() {
        return std::make_unique<CountingParse>();
    }
};

class CountingLogicalStage final : public TransformLogicalAggStage {
public:
    static int alive;

    CountingLogicalStage() : TransformLogicalAggStage() {
        ++alive;
    }

    ~CountingLogicalStage() override {
        --alive;
    }

    static inline std::unique_ptr<sdk::LogicalAggStage> make() {
        return std::make_unique<CountingLogicalStage>();
    }
};

inline int CountingParse::alive = 0;
inline int CountingAst::alive = 0;
inline int CountingLogicalStage::alive = 0;

class NestedDesugaringParseNode final : public sdk::AggStageParseNode {
public:
    NestedDesugaringParseNode() : sdk::AggStageParseNode(kNestedDesugaringName) {}

    static constexpr size_t kExpansionSize = 2;

    size_t getExpandedSize() const override {
        return kExpansionSize;
    }

    std::vector<VariantNodeHandle> expand() const override {
        std::vector<VariantNodeHandle> expanded;
        expanded.reserve(kExpansionSize);
        expanded.emplace_back(sdk::makeNegotiatedHandle<AggStageAstNodeHandle>(
            new sdk::ExtensionAggStageAstNodeAdapter(CountingAst::make())));
        expanded.emplace_back(sdk::makeNegotiatedHandle<AggStageParseNodeHandle>(
            new sdk::ExtensionAggStageParseNodeAdapter(CountingParse::make())));
        return expanded;
    }

    BSONObj getQueryShape(const QueryShapeOptsHandle& ctx) const override {
        return BSONObj();
    }

    std::unique_ptr<sdk::AggStageParseNode> clone() const override {
        return std::make_unique<NestedDesugaringParseNode>();
    }

    static inline std::unique_ptr<sdk::AggStageParseNode> make() {
        return std::make_unique<NestedDesugaringParseNode>();
    }
};

class GetExpandedSizeLessThanActualExpansionSizeParseNode final : public sdk::AggStageParseNode {
public:
    GetExpandedSizeLessThanActualExpansionSizeParseNode()
        : sdk::AggStageParseNode(kGetExpandedSizeLessName) {}

    static constexpr size_t kExpansionSize = 2;

    size_t getExpandedSize() const override {
        return kExpansionSize - 1;
    }

    std::vector<VariantNodeHandle> expand() const override {
        std::vector<VariantNodeHandle> expanded;
        expanded.reserve(kExpansionSize);
        expanded.emplace_back(sdk::makeNegotiatedHandle<AggStageAstNodeHandle>(
            new sdk::ExtensionAggStageAstNodeAdapter(CountingAst::make())));
        expanded.emplace_back(sdk::makeNegotiatedHandle<AggStageParseNodeHandle>(
            new sdk::ExtensionAggStageParseNodeAdapter(CountingParse::make())));
        return expanded;
    }

    BSONObj getQueryShape(const QueryShapeOptsHandle& ctx) const override {
        return BSONObj();
    }

    std::unique_ptr<sdk::AggStageParseNode> clone() const override {
        return std::make_unique<GetExpandedSizeLessThanActualExpansionSizeParseNode>();
    }

    static inline std::unique_ptr<sdk::AggStageParseNode> make() {
        return std::make_unique<GetExpandedSizeLessThanActualExpansionSizeParseNode>();
    }
};

class GetExpandedSizeGreaterThanActualExpansionSizeParseNode final : public sdk::AggStageParseNode {
public:
    GetExpandedSizeGreaterThanActualExpansionSizeParseNode()
        : sdk::AggStageParseNode(kGetExpandedSizeGreaterName) {}

    static constexpr size_t kExpansionSize = 2;

    size_t getExpandedSize() const override {
        return kExpansionSize + 1;
    }

    std::vector<VariantNodeHandle> expand() const override {
        std::vector<VariantNodeHandle> expanded;
        expanded.reserve(kExpansionSize);
        expanded.emplace_back(sdk::makeNegotiatedHandle<AggStageAstNodeHandle>(
            new sdk::ExtensionAggStageAstNodeAdapter(CountingAst::make())));
        expanded.emplace_back(sdk::makeNegotiatedHandle<AggStageParseNodeHandle>(
            new sdk::ExtensionAggStageParseNodeAdapter(CountingParse::make())));
        return expanded;
    }

    BSONObj getQueryShape(const QueryShapeOptsHandle& ctx) const override {
        return BSONObj();
    }

    std::unique_ptr<sdk::AggStageParseNode> clone() const override {
        return std::make_unique<GetExpandedSizeGreaterThanActualExpansionSizeParseNode>();
    }

    static inline std::unique_ptr<sdk::AggStageParseNode> make() {
        return std::make_unique<GetExpandedSizeGreaterThanActualExpansionSizeParseNode>();
    }
};

class ExpandToHostParseNode : public sdk::AggStageParseNode {
public:
    ExpandToHostParseNode() : sdk::AggStageParseNode(kExpandToHostName) {}

    static constexpr size_t kExpansionSize = 1;

    size_t getExpandedSize() const override {
        return kExpansionSize;
    }

    std::vector<mongo::extension::VariantNodeHandle> expand() const override {
        std::vector<mongo::extension::VariantNodeHandle> expanded;
        auto spec = BSON(stringViewToStringData(kExpandToHostName) << BSONObj());
        expanded.emplace_back(
            sdk::HostServicesAPI::getInstance()->createHostAggStageParseNode(spec));
        return expanded;
    }

    BSONObj getQueryShape(const QueryShapeOptsHandle& ctx) const override {
        return BSONObj();
    }

    std::unique_ptr<sdk::AggStageParseNode> clone() const override {
        return std::make_unique<ExpandToHostParseNode>();
    }

    static inline std::unique_ptr<sdk::AggStageParseNode> make() {
        return std::make_unique<ExpandToHostParseNode>();
    }
};

class NameMismatchParseNode : public sdk::TestParseNode<TransformAggStageAstNode> {
public:
    NameMismatchParseNode() : TestParseNode("$nameB", BSONObj()) {}

    std::unique_ptr<sdk::AggStageParseNode> clone() const override {
        return std::make_unique<NameMismatchParseNode>();
    }

    static inline std::unique_ptr<sdk::AggStageParseNode> make() {
        return std::make_unique<NameMismatchParseNode>();
    }
};

// parse() yields a parse node whose name ("$nameB") differs from the descriptor's ("$nameA") to
// exercise the host's name-mismatch tripwire.
class NameMismatchStageDescriptor
    : public sdk::TestStageDescriptor<"$nameA", NameMismatchParseNode> {
public:
    static inline std::unique_ptr<sdk::AggStageDescriptor> make() {
        return std::make_unique<NameMismatchStageDescriptor>();
    }
};

/**
 * An OperationMetricsBase implementation that stores a BSON document supplied via update() and
 * returns it verbatim from serialize(). Suitable for stages that snapshot an externally-computed
 * metrics document (e.g. host OpDebug metrics) rather than accumulating their own counters.
 */
class BSONSnapshotOperationMetrics : public sdk::OperationMetricsBase {
public:
    BSONObj serialize() const override {
        return _metrics;
    }

    void update(MongoExtensionByteView view) override {
        _metrics = extension::bsonObjFromByteView(view).getOwned();
    }

private:
    BSONObj _metrics;
};

/**
 * =========================================================
 * Sharding-related testing
 * =========================================================
 */
class MockQueryExecutionContext : public host_connector::QueryExecutionContextBase {
public:
    Status checkForInterrupt() const override {
        return Status::OK();
    }

    UnownedOperationMetricsHandle getMetrics(
        const std::string& stageName, const UnownedExecAggStageHandle& execStage) const override {
        return UnownedOperationMetricsHandle{nullptr};
    }

    int64_t getDeadlineTimestampMs() const override {
        return std::numeric_limits<int64_t>::max();
    }

    BSONObj getHostMetrics(const std::vector<std::string>& metricNames) const override {
        return BSONObj{};
    }
};

static constexpr std::string_view kMergeOnlyDPLStageName = "$mergeOnlyDPL";

/**
 * MergeOnlyDPLLogicalStage is a logical stage that returns DPL with merge-only stages
 * containing all three types of VariantDPLHandle.
 */
class MergeOnlyDPLLogicalStage : public TransformLogicalAggStage {
public:
    MergeOnlyDPLLogicalStage() : TransformLogicalAggStage(kMergeOnlyDPLStageName, BSONObj()) {}

    boost::optional<sdk::DistributedPlanLogic> getDistributedPlanLogic() const override {
        sdk::DistributedPlanLogic dpl;

        {
            // Create a merging pipeline with all three types of VariantDPLHandle.
            std::vector<VariantDPLHandle> elements;
            // Host-defined parse node.
            elements.emplace_back(sdk::makeNegotiatedHandle<extension::AggStageParseNodeHandle>(
                new host::HostAggStageParseNodeAdapter(
                    TransformHostParseNode::make(BSON("$match" << BSON("a" << 1))),
                    sdk::negotiatedCapabilityVersion())));
            // Extension-defined parse node.
            elements.emplace_back(sdk::makeNegotiatedHandle<extension::AggStageParseNodeHandle>(
                new sdk::ExtensionAggStageParseNodeAdapter(
                    std::make_unique<TransformAggStageParseNode>())));
            // Logical stage handle.
            elements.emplace_back(sdk::makeNegotiatedHandle<extension::LogicalAggStageHandle>(
                new sdk::ExtensionLogicalAggStageAdapter(
                    std::make_unique<MergeOnlyDPLLogicalStage>())));
            dpl.mergingPipeline = sdk::DPLArrayContainer(std::move(elements));
        }

        return dpl;
    }

    static inline std::unique_ptr<LogicalAggStage> make() {
        return std::make_unique<MergeOnlyDPLLogicalStage>();
    }
};

}  // namespace mongo::extension::sdk::shared_test_stages
