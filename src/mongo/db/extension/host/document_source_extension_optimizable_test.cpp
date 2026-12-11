// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/extension/host/document_source_extension_optimizable.h"

#include "mongo/base/error_codes.h"
#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/exec/agg/document_source_to_stage_registry.h"
#include "mongo/db/exec/agg/mock_stage.h"
#include "mongo/db/exec/document_value/document_value_test_util.h"
#include "mongo/db/extension/host/aggregation_stage/parse_node.h"
#include "mongo/db/extension/host/extension_search_server_status.h"
#include "mongo/db/extension/host/extension_vector_search_server_status.h"
#include "mongo/db/extension/host/host_portal.h"
#include "mongo/db/extension/host_connector/adapter/host_services_adapter.h"
#include "mongo/db/extension/sdk/aggregation_stage.h"
#include "mongo/db/extension/sdk/extension_factory.h"
#include "mongo/db/extension/sdk/host_services.h"
#include "mongo/db/extension/sdk/query_shape_opts_handle.h"
#include "mongo/db/extension/sdk/tests/fruits_test_stage.h"
#include "mongo/db/extension/sdk/tests/sdk_test.h"
#include "mongo/db/extension/sdk/tests/shared_test_stages.h"
#include "mongo/db/incremental_feature_rollout.h"
#include "mongo/db/namespace_string_util.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/pipeline/aggregation_context_fixture.h"
#include "mongo/db/pipeline/document_source_documents.h"
#include "mongo/db/pipeline/document_source_limit.h"
#include "mongo/db/pipeline/lite_parsed_desugarer.h"
#include "mongo/db/pipeline/lite_parsed_document_source.h"
#include "mongo/db/pipeline/lite_parsed_pipeline.h"
#include "mongo/db/pipeline/pipeline_factory.h"
#include "mongo/db/pipeline/search/document_source_internal_search_id_lookup.h"
#include "mongo/db/pipeline/search/search_helper.h"
#include "mongo/db/pipeline/visitors/document_source_visitor_docs_needed_bounds.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/serialization_context.h"
#include "mongo/util/time_support.h"

#include <string_view>

namespace mongo::extension {
using namespace std::literals::string_view_literals;

namespace {
const auto nss = NamespaceString::createNamespaceString_forTest("document_source_extension_test"sv);
constexpr CapabilityVersion kTestCapability = sdk::SdkTest::kTestCapability;
}  // namespace

/**
 * A parse node that expands into one CustomProperties AST node per BSON in `propertiesList`,
 * giving tests precise control over the static properties of each individual expanded stage.
 */
class MultiCustomPropertiesParseNode : public sdk::AggStageParseNode {
public:
    static inline const std::string kStageName = "$multiCustomProperties";

    explicit MultiCustomPropertiesParseNode(std::vector<BSONObj> propertiesList,
                                            std::string stageName = kStageName)
        : sdk::AggStageParseNode(std::move(stageName)),
          _propertiesList(std::move(propertiesList)) {}

    size_t getExpandedSize() const override {
        return _propertiesList.size();
    }

    std::vector<VariantNodeHandle> expand() const override {
        std::vector<VariantNodeHandle> out;
        out.reserve(_propertiesList.size());
        for (const auto& properties : _propertiesList) {
            out.emplace_back(AggStageAstNodeHandle{
                new sdk::ExtensionAggStageAstNodeAdapter(
                    std::make_unique<sdk::shared_test_stages::CustomPropertiesAstNode>(properties)),
                kTestCapability});
        }
        return out;
    }

    BSONObj getQueryShape(const sdk::QueryShapeOptsHandle&) const override {
        return BSONObj();
    }

    std::unique_ptr<sdk::AggStageParseNode> clone() const override {
        return std::make_unique<MultiCustomPropertiesParseNode>(_propertiesList,
                                                                std::string(getName()));
    }

private:
    std::vector<BSONObj> _propertiesList;
};

class DocumentSourceExtensionOptimizableTest : public AggregationContextFixture {
public:
    DocumentSourceExtensionOptimizableTest() : DocumentSourceExtensionOptimizableTest(nss) {}
    explicit DocumentSourceExtensionOptimizableTest(NamespaceString nsString)
        : AggregationContextFixture(std::move(nsString)) {};

    void setUp() override {
        AggregationContextFixture::setUp();
        extension::sdk::HostServicesAPI::setHostServicesForTest(
            extension::host_connector::getHostServices(kTestCapability), kTestCapability);
    }

    /**
     * Helper to create test pipeline.
     */
    std::unique_ptr<Pipeline> buildTestPipeline(const std::vector<BSONObj>& rawPipeline) {
        auto expCtx = getExpCtx();
        expCtx->setNamespaceString(_nss);
        expCtx->setInRouter(false);

        return pipeline_factory::makePipeline(
            rawPipeline, expCtx, pipeline_factory::kOptionsMinimal);
    }

    BSONObj createDummySpecFromStageName(std::string_view stageName) {
        return BSON(std::string(stageName) << BSONObj());
    }

    host::DocumentSourceExtensionOptimizable::LiteParsedExpanded
    makeLiteParsedExpandedFromProperties(
        BSONObj properties,
        std::string stageName,
        LiteParsedDocumentSource::LiteParsedOverridesPolicy liteParsedOverridesPolicy = {}) {
        auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
            std::make_unique<sdk::shared_test_stages::CustomPropertiesAstNode>(properties));
        auto handle = AggStageAstNodeHandle{astNode, kTestCapability};
        return host::DocumentSourceExtensionOptimizable::LiteParsedExpanded(
            std::move(stageName), std::move(handle), _nss, nullptr, liteParsedOverridesPolicy);
    }

    /**
     * Builds a LiteParsedExpandable whose expansion is a list of CustomProperties AST nodes, one
     * per entry in `propertiesList`. This lets a test control the per-stage static properties
     * (providedMetadataFields, isSelectionStage) of every expanded stage independently, so the
     * pipeline-level reductions in LiteParsedExpandable (isRankedStage/isScoredStage/
     * isSelectionStage) can be exercised over multi-stage expansions.
     */
    host::DocumentSourceExtensionOptimizable::LiteParsedExpandable
    makeLiteParsedExpandableFromPropertiesList(
        std::vector<BSONObj> propertiesList,
        std::string stageName = MultiCustomPropertiesParseNode::kStageName) {
        auto parseNode = new sdk::ExtensionAggStageParseNodeAdapter(
            std::make_unique<MultiCustomPropertiesParseNode>(std::move(propertiesList),
                                                             std::move(stageName)));
        AggStageParseNodeHandle handle{parseNode, kTestCapability};
        BSONObj stageBson = createDummySpecFromStageName(std::string(handle->getName()));
        return host::DocumentSourceExtensionOptimizable::LiteParsedExpandable(
            stageBson.firstElement(), std::move(handle), _nss, LiteParserOptions{});
    }

protected:
    NamespaceString _nss = NamespaceString::createNamespaceString_forTest(
        boost::none, "document_source_extension_test");

    sdk::ExtensionAggStageDescriptorAdapter _transformStaticDescriptor{
        sdk::shared_test_stages::TransformAggStageDescriptor::make()};

    sdk::ExtensionAggStageDescriptorAdapter _internalTransformStaticDescriptor{
        sdk::shared_test_stages::InternalTransformAggStageDescriptor::make()};

    static inline BSONObj kValidSpec = BSON(
        sdk::shared_test_stages::TransformAggStageDescriptor::kStageName << BSON("foo" << true));
    static inline BSONObj kInvalidSpec =
        BSON(sdk::shared_test_stages::TransformAggStageDescriptor::kStageName << BSONObj());
};

TEST_F(DocumentSourceExtensionOptimizableTest, ParseTransformSuccess) {
    // Try to parse pipeline with custom extension stage before registering the extension,
    // should fail.
    std::vector<BSONObj> testPipeline{kValidSpec};
    ASSERT_THROWS_CODE(buildTestPipeline(testPipeline), AssertionException, 40324);
    // Register the extension stage and try to reparse.

    std::unique_ptr<host::HostPortal> hostPortal =
        std::make_unique<host::HostPortal>(kTestCapability);
    host_connector::HostPortalAdapter portal{1, "", std::move(hostPortal)};
    portal.getImpl().registerStageDescriptor(&_transformStaticDescriptor);

    // Extension stages are not part of the Stable API.
    auto lpds = LiteParsedDocumentSource::parse(_nss, kValidSpec, LiteParserOptions{});
    ASSERT_EQUALS(lpds->getClientType(), AllowedWithClientType::kAny);
    ASSERT_EQUALS(lpds->getApiStrict(), AllowedWithApiStrict::kNeverInVersion1);

    auto parsedPipeline = buildTestPipeline(testPipeline);
    ASSERT(parsedPipeline);

    ASSERT_EQUALS(parsedPipeline->size(), 1u);
    const auto* stagePtr = parsedPipeline->peekFront();
    ASSERT_TRUE(stagePtr != nullptr);
    ASSERT_EQUALS(std::string(stagePtr->getSourceName()),
                  sdk::shared_test_stages::TransformAggStageDescriptor::kStageName);
    auto serializedPipeline = parsedPipeline->serializeToBson(
        query_shape::SerializationOptions::kDebugQueryShapeSerializeOptions);
    ASSERT_EQUALS(serializedPipeline.size(), 1u);
    // The extension is in the form of DocumentSourceExtensionForQueryShape at this point, which
    // serializes to its query shape. The transform extension's query shape is just its stage
    // definition.
    ASSERT_BSONOBJ_EQ(serializedPipeline[0], kValidSpec);
}

TEST_F(DocumentSourceExtensionOptimizableTest, RegisterInternalStageRestrictsClientType) {
    std::unique_ptr<host::HostPortal> hostPortal =
        std::make_unique<host::HostPortal>(kTestCapability);
    host_connector::HostPortalAdapter portal{1, "", std::move(hostPortal)};
    portal.getImpl().registerStageDescriptor(&_internalTransformStaticDescriptor);

    BSONObj internalSpec =
        BSON(sdk::shared_test_stages::InternalTransformAggStageDescriptor::kStageName << BSONObj());
    auto lpds = LiteParsedDocumentSource::parse(_nss, internalSpec, LiteParserOptions{});
    ASSERT_EQUALS(lpds->getClientType(), AllowedWithClientType::kInternal);
    ASSERT_EQUALS(lpds->getApiStrict(), AllowedWithApiStrict::kInternal);

    // clone() must preserve the metadata: the router copies the LiteParsedPipeline (cloning every
    // stage spec) before validating, so a clone that dropped kInternal would escape client-type
    // validation on mongos.
    auto cloned = lpds->clone();
    ASSERT_EQUALS(cloned->getClientType(), AllowedWithClientType::kInternal);
    ASSERT_EQUALS(cloned->getApiStrict(), AllowedWithApiStrict::kInternal);
}

TEST_F(DocumentSourceExtensionOptimizableTest, ExpandToExtAst) {
    auto rootParseNode = new sdk::ExtensionAggStageParseNodeAdapter(
        std::make_unique<sdk::shared_test_stages::ExpandToExtAstParseNode>());
    AggStageParseNodeHandle rootHandle{rootParseNode, kTestCapability};
    BSONObj stageBson = createDummySpecFromStageName(sdk::shared_test_stages::kExpandToExtAstName);
    host::DocumentSourceExtensionOptimizable::LiteParsedExpandable lp(
        stageBson.firstElement(), std::move(rootHandle), _nss, LiteParserOptions{});

    const auto& expanded = lp.getExpandedPipeline();
    ASSERT_EQUALS(expanded.size(), 1);

    // Expanded pipeline contains LiteParsedExpanded.
    auto* first = dynamic_cast<host::DocumentSourceExtensionOptimizable::LiteParsedExpanded*>(
        expanded[0].get());
    ASSERT_TRUE(first != nullptr);
    ASSERT_EQ(first->getParseTimeName(), std::string(sdk::shared_test_stages::kTransformName));
}

TEST_F(DocumentSourceExtensionOptimizableTest, ExpandToExtParse) {
    auto rootParseNode = new sdk::ExtensionAggStageParseNodeAdapter(
        std::make_unique<sdk::shared_test_stages::ExpandToExtParseParseNode>());
    AggStageParseNodeHandle rootHandle{rootParseNode, kTestCapability};
    BSONObj stageBson =
        createDummySpecFromStageName(sdk::shared_test_stages::kExpandToExtParseName);
    host::DocumentSourceExtensionOptimizable::LiteParsedExpandable lp(
        stageBson.firstElement(), std::move(rootHandle), _nss, LiteParserOptions{});

    const auto& expanded = lp.getExpandedPipeline();
    ASSERT_EQUALS(expanded.size(), 1);

    // Expanded pipeline contains LiteParsedExpanded.
    auto* first = dynamic_cast<host::DocumentSourceExtensionOptimizable::LiteParsedExpanded*>(
        expanded[0].get());
    ASSERT_TRUE(first != nullptr);
    ASSERT_EQ(first->getParseTimeName(), std::string(sdk::shared_test_stages::kTransformName));
}

TEST_F(DocumentSourceExtensionOptimizableTest, ExpandToHostParse) {
    auto rootParseNode = new sdk::ExtensionAggStageParseNodeAdapter(
        std::make_unique<sdk::shared_test_stages::ExpandToHostParseParseNode>());
    AggStageParseNodeHandle rootHandle{rootParseNode, kTestCapability};
    BSONObj stageBson =
        createDummySpecFromStageName(sdk::shared_test_stages::kExpandToHostParseName);

    host::DocumentSourceExtensionOptimizable::LiteParsedExpandable lp(
        stageBson.firstElement(), std::move(rootHandle), _nss, LiteParserOptions{});

    const auto& expanded = lp.getExpandedPipeline();
    ASSERT_EQUALS(expanded.size(), 1);

    // Expanded pipeline contains LiteParsedDocumentSource.
    auto* lpds = dynamic_cast<LiteParsedDocumentSource*>(expanded[0].get());
    ASSERT_TRUE(lpds != nullptr);
    ASSERT_EQ(lpds->getParseTimeName(), std::string(DocumentSourceMatch::kStageName));

    // It is not an instance of LiteParsedExpanded.
    auto* notExpanded = dynamic_cast<host::DocumentSourceExtensionOptimizable::LiteParsedExpanded*>(
        expanded[0].get());
    ASSERT_TRUE(notExpanded == nullptr);
}

TEST_F(DocumentSourceExtensionOptimizableTest, ExpandToMixed) {
    auto rootParseNode = new sdk::ExtensionAggStageParseNodeAdapter(
        std::make_unique<sdk::shared_test_stages::ExpandToMixedParseNode>());
    AggStageParseNodeHandle rootHandle{rootParseNode, kTestCapability};
    BSONObj stageBson = createDummySpecFromStageName(sdk::shared_test_stages::kExpandToMixedName);
    host::DocumentSourceExtensionOptimizable::LiteParsedExpandable lp(
        stageBson.firstElement(), std::move(rootHandle), _nss, LiteParserOptions{});

    const auto& expanded = lp.getExpandedPipeline();
    ASSERT_EQUALS(expanded.size(), 4);

    auto* first = dynamic_cast<host::DocumentSourceExtensionOptimizable::LiteParsedExpanded*>(
        expanded[0].get());
    ASSERT_TRUE(first != nullptr);

    auto* second = dynamic_cast<host::DocumentSourceExtensionOptimizable::LiteParsedExpanded*>(
        expanded[1].get());
    ASSERT_TRUE(second != nullptr);

    // This one is NOT LiteParsedExpanded.
    auto* third = expanded[2].get();
    ASSERT_TRUE(third != nullptr);
    ASSERT_TRUE(dynamic_cast<host::DocumentSourceExtensionOptimizable::LiteParsedExpanded*>(
                    third) == nullptr);

    auto* fourth = expanded[3].get();
    ASSERT_TRUE(fourth != nullptr);

    ASSERT_EQ(first->getParseTimeName(), std::string(sdk::shared_test_stages::kTransformName));
    ASSERT_EQ(second->getParseTimeName(), std::string(sdk::shared_test_stages::kTransformName));
    ASSERT_EQ(third->getParseTimeName(), std::string(DocumentSourceMatch::kStageName));
    ASSERT_EQ(fourth->getParseTimeName(),
              std::string(DocumentSourceInternalSearchIdLookUp::kStageName));
}

TEST_F(DocumentSourceExtensionOptimizableTest, ExpandedPipelineIsComputedOnce) {
    sdk::shared_test_stages::ExpandToExtParseParseNode::expandCalls = 0;

    auto rootParseNode = new sdk::ExtensionAggStageParseNodeAdapter(
        std::make_unique<sdk::shared_test_stages::ExpandToExtParseParseNode>());
    AggStageParseNodeHandle rootHandle{rootParseNode, kTestCapability};
    BSONObj stageBson =
        createDummySpecFromStageName(sdk::shared_test_stages::kExpandToExtParseName);
    host::DocumentSourceExtensionOptimizable::LiteParsedExpandable lp(
        stageBson.firstElement(), std::move(rootHandle), _nss, LiteParserOptions{});

    // expand() was called during LiteParsedExpandable construction
    ASSERT_EQUALS(sdk::shared_test_stages::ExpandToExtParseParseNode::expandCalls, 1);

    // Cached expanded pipeline is accessed.
    [[maybe_unused]] const auto& firstExpanded = lp.getExpandedPipeline();
    ASSERT_EQUALS(sdk::shared_test_stages::ExpandToExtParseParseNode::expandCalls, 1);

    // Cached expanded pipeline is accessed.
    [[maybe_unused]] const auto& secondExpanded = lp.getExpandedPipeline();
    ASSERT_EQUALS(sdk::shared_test_stages::ExpandToExtParseParseNode::expandCalls, 1);
}

namespace {
static constexpr std::string_view kExpandToHostBadSpecName = "$expandToHostBadSpec";
static const BSONObj kBadQuerySettingsSpec = BSON("$querySettings" << 1);

class ExpandToHostParseBadSpecParseNode : public sdk::AggStageParseNode {
public:
    ExpandToHostParseBadSpecParseNode() : sdk::AggStageParseNode(kExpandToHostBadSpecName) {}

    static constexpr size_t kExpansionSize = 1;

    size_t getExpandedSize() const override {
        return kExpansionSize;
    }

    std::vector<VariantNodeHandle> expand() const override {
        std::vector<VariantNodeHandle> out;
        out.reserve(kExpansionSize);
        // $querySettings stage expects a document as argument
        out.emplace_back(AggStageParseNodeHandle{
            new host::HostAggStageParseNodeAdapter(
                sdk::shared_test_stages::TransformHostParseNode::make(kBadQuerySettingsSpec),
                kTestCapability),
            kTestCapability});
        return out;
    }

    BSONObj getQueryShape(const sdk::QueryShapeOptsHandle&) const override {
        return BSONObj();
    }

    std::unique_ptr<AggStageParseNode> clone() const override {
        return std::make_unique<ExpandToHostParseBadSpecParseNode>();
    }
};
}  // namespace

TEST_F(DocumentSourceExtensionOptimizableTest, ExpandToHostAst) {
    auto rootParseNode = new sdk::ExtensionAggStageParseNodeAdapter(
        std::make_unique<sdk::shared_test_stages::ExpandToHostAstParseNode>());
    AggStageParseNodeHandle rootHandle{rootParseNode, kTestCapability};

    BSONObj stageBson = createDummySpecFromStageName(sdk::shared_test_stages::kExpandToHostAstName);
    host::DocumentSourceExtensionOptimizable::LiteParsedExpandable lp(
        stageBson.firstElement(), std::move(rootHandle), _nss, LiteParserOptions{});

    const auto& expanded = lp.getExpandedPipeline();
    ASSERT_EQUALS(expanded.size(), 1);

    // Expanded pipeline contains LiteParsedDocumentSource.
    auto* lpds = dynamic_cast<LiteParsedDocumentSource*>(expanded[0].get());
    ASSERT_TRUE(lpds != nullptr);
    ASSERT_EQ(lpds->getParseTimeName(),
              std::string(DocumentSourceInternalSearchIdLookUp::kStageName));
}

TEST_F(DocumentSourceExtensionOptimizableTest, ExpandPropagatesHostLiteParseFailure) {
    auto* rootParseNode = new sdk::ExtensionAggStageParseNodeAdapter(
        std::make_unique<ExpandToHostParseBadSpecParseNode>());
    AggStageParseNodeHandle rootHandle{rootParseNode, kTestCapability};

    BSONObj stageBson = createDummySpecFromStageName(kExpandToHostBadSpecName);
    ASSERT_THROWS_CODE(
        [&] {
            host::DocumentSourceExtensionOptimizable::LiteParsedExpandable lp(
                stageBson.firstElement(), std::move(rootHandle), _nss, {});
        }(),
        AssertionException,
        7746800);
}

TEST_F(DocumentSourceExtensionOptimizableTest, ExpandRecursesMultipleLevels) {
    auto rootParseNode = new sdk::ExtensionAggStageParseNodeAdapter(
        std::make_unique<sdk::shared_test_stages::TopParseNode>());
    AggStageParseNodeHandle rootHandle{rootParseNode, kTestCapability};
    BSONObj stageBson = createDummySpecFromStageName(sdk::shared_test_stages::kTopName);
    host::DocumentSourceExtensionOptimizable::LiteParsedExpandable lp(
        stageBson.firstElement(), std::move(rootHandle), _nss, LiteParserOptions{});

    const auto& expanded = lp.getExpandedPipeline();
    ASSERT_EQUALS(expanded.size(), 4);

    auto* first = dynamic_cast<host::DocumentSourceExtensionOptimizable::LiteParsedExpanded*>(
        expanded[0].get());
    ASSERT_TRUE(first != nullptr);
    ASSERT_EQ(first->getParseTimeName(), std::string(sdk::shared_test_stages::kLeafAName));

    auto* second = dynamic_cast<host::DocumentSourceExtensionOptimizable::LiteParsedExpanded*>(
        expanded[1].get());
    ASSERT_TRUE(second != nullptr);
    ASSERT_EQ(second->getParseTimeName(), std::string(sdk::shared_test_stages::kLeafBName));

    auto* third = dynamic_cast<host::DocumentSourceExtensionOptimizable::LiteParsedExpanded*>(
        expanded[2].get());
    ASSERT_TRUE(third != nullptr);
    ASSERT_EQ(third->getParseTimeName(), std::string(sdk::shared_test_stages::kLeafCName));

    auto* fourth = dynamic_cast<host::DocumentSourceExtensionOptimizable::LiteParsedExpanded*>(
        expanded[3].get());
    ASSERT_TRUE(fourth != nullptr);
    ASSERT_EQ(fourth->getParseTimeName(), std::string(sdk::shared_test_stages::kLeafDName));
}

namespace {
static constexpr std::string_view kDepthLeafName = "$depthLeaf";
static constexpr std::string_view kAdjCycleName = "$adjacentCycle";
static constexpr std::string_view kNodeAName = "$nodeA";
static constexpr std::string_view kNodeBName = "$nodeB";
static constexpr std::string_view kTopSameNameChildren = "$topSameNameChildren";

// Leaf AST used by several tests
class DepthLeafAstNode : public sdk::AggStageAstNode {
public:
    DepthLeafAstNode() : sdk::AggStageAstNode(kDepthLeafName) {}

    std::unique_ptr<sdk::LogicalAggStage> promote(
        const ::MongoExtensionCatalogContext& catalogContext) const override {
        return std::make_unique<sdk::shared_test_stages::TransformLogicalAggStage>();
    }

    std::unique_ptr<AggStageAstNode> clone() const override {
        return std::make_unique<DepthLeafAstNode>();
    }
};

// Helper to ensure each recursive stage used for depth checking has a unique name.
static std::string_view makeRecursiveDepthName(int remaining) {
    static thread_local std::string buf;
    buf = str::stream() << "$depthChain#" << remaining;
    return std::string_view{buf.data(), buf.size()};
}

// Depth chain builder that emits a single recursive child until depth = 0, at which it ends by
// emitting a leaf AST.
class DepthChainParseNode : public sdk::AggStageParseNode {
public:
    DepthChainParseNode(int remaining)
        : sdk::AggStageParseNode(makeRecursiveDepthName(remaining)), _remaining(remaining) {}

    size_t getExpandedSize() const override {
        return 1;
    }

    std::vector<VariantNodeHandle> expand() const override {
        std::vector<VariantNodeHandle> out;
        out.reserve(1);
        if (_remaining > 0) {
            out.emplace_back(
                AggStageParseNodeHandle{new sdk::ExtensionAggStageParseNodeAdapter(
                                            std::make_unique<DepthChainParseNode>(_remaining - 1)),
                                        kTestCapability});
        } else {
            out.emplace_back(AggStageAstNodeHandle{
                new sdk::ExtensionAggStageAstNodeAdapter(std::make_unique<DepthLeafAstNode>()),
                kTestCapability});
        }
        return out;
    }

    BSONObj getQueryShape(const sdk::QueryShapeOptsHandle&) const override {
        return {};
    }

    std::unique_ptr<AggStageParseNode> clone() const override {
        return std::make_unique<DepthChainParseNode>(_remaining);
    }

private:
    int _remaining;
};

// Adjacent cycle where a stage expands into itself: A -> A
class AdjacentCycleParseNode : public sdk::AggStageParseNode {
public:
    AdjacentCycleParseNode() : sdk::AggStageParseNode(kAdjCycleName) {}

    size_t getExpandedSize() const override {
        return 1;
    }

    std::vector<VariantNodeHandle> expand() const override {
        std::vector<VariantNodeHandle> out;
        out.reserve(1);
        out.emplace_back(AggStageParseNodeHandle{
            new sdk::ExtensionAggStageParseNodeAdapter(std::make_unique<AdjacentCycleParseNode>()),
            kTestCapability});
        return out;
    }

    BSONObj getQueryShape(const sdk::QueryShapeOptsHandle&) const override {
        return {};
    }

    std::unique_ptr<AggStageParseNode> clone() const override {
        return std::make_unique<AdjacentCycleParseNode>();
    }
};

// Non-adjacent cycle where a stage expands into a stage that then expands into itself: A -> B -> A
class NodeAParseNode : public sdk::AggStageParseNode {
public:
    NodeAParseNode() : sdk::AggStageParseNode(kNodeAName) {}

    size_t getExpandedSize() const override {
        return 1;
    }

    std::vector<VariantNodeHandle> expand() const override;

    BSONObj getQueryShape(const sdk::QueryShapeOptsHandle&) const override {
        return {};
    }

    std::unique_ptr<AggStageParseNode> clone() const override {
        return std::make_unique<NodeAParseNode>();
    }
};

class NodeBParseNode : public sdk::AggStageParseNode {
public:
    NodeBParseNode() : sdk::AggStageParseNode(kNodeBName) {}

    size_t getExpandedSize() const override {
        return 1;
    }

    std::vector<VariantNodeHandle> expand() const override;

    BSONObj getQueryShape(const sdk::QueryShapeOptsHandle&) const override {
        return {};
    }

    std::unique_ptr<AggStageParseNode> clone() const override {
        return std::make_unique<NodeBParseNode>();
    }
};

std::vector<VariantNodeHandle> NodeAParseNode::expand() const {
    std::vector<VariantNodeHandle> out;
    out.reserve(1);
    out.emplace_back(AggStageParseNodeHandle{
        new sdk::ExtensionAggStageParseNodeAdapter(std::make_unique<NodeBParseNode>()),
        kTestCapability});
    return out;
}

std::vector<VariantNodeHandle> NodeBParseNode::expand() const {
    std::vector<VariantNodeHandle> out;
    out.reserve(1);
    out.emplace_back(AggStageParseNodeHandle{
        new sdk::ExtensionAggStageParseNodeAdapter(std::make_unique<NodeAParseNode>()),
        kTestCapability});
    return out;
}

// Expands into siblings with the same stage name. They are expanded on separate paths, so this must
// succeed.
class TopSameNameChildrenParseNode : public sdk::AggStageParseNode {
public:
    TopSameNameChildrenParseNode() : sdk::AggStageParseNode(kTopSameNameChildren) {}

    size_t getExpandedSize() const override {
        return 2;
    }

    std::vector<VariantNodeHandle> expand() const override {
        std::vector<VariantNodeHandle> out;
        out.reserve(2);
        out.emplace_back(AggStageParseNodeHandle{
            new sdk::ExtensionAggStageParseNodeAdapter(
                std::make_unique<sdk::shared_test_stages::TransformAggStageParseNode>()),
            kTestCapability});
        out.emplace_back(AggStageParseNodeHandle{
            new sdk::ExtensionAggStageParseNodeAdapter(
                std::make_unique<sdk::shared_test_stages::TransformAggStageParseNode>()),
            kTestCapability});
        return out;
    }

    BSONObj getQueryShape(const sdk::QueryShapeOptsHandle&) const override {
        return {};
    }

    std::unique_ptr<AggStageParseNode> clone() const override {
        return std::make_unique<TopSameNameChildrenParseNode>();
    }
};
}  // namespace

TEST_F(DocumentSourceExtensionOptimizableTest, ExpandToMaxDepthSucceeds) {
    // Chain length 10 -> exactly hits kMaxExpansionDepth (default 10) on deepest frame.
    auto depth = host::DocumentSourceExtensionOptimizable::LiteParsedExpandable::kMaxExpansionDepth;
    auto* rootParseNode =
        new sdk::ExtensionAggStageParseNodeAdapter(std::make_unique<DepthChainParseNode>(depth));
    AggStageParseNodeHandle rootHandle{rootParseNode, kTestCapability};

    BSONObj stageBson = createDummySpecFromStageName(makeRecursiveDepthName(depth));
    host::DocumentSourceExtensionOptimizable::LiteParsedExpandable lp(
        stageBson.firstElement(), std::move(rootHandle), _nss, LiteParserOptions{});

    const auto& expanded = lp.getExpandedPipeline();
    // Final expansion produces exactly one AST leaf.
    ASSERT_EQUALS(expanded.size(), 1);
    auto* leaf = dynamic_cast<host::DocumentSourceExtensionOptimizable::LiteParsedExpanded*>(
        expanded[0].get());
    ASSERT_TRUE(leaf != nullptr);
    ASSERT_EQ(leaf->getParseTimeName(), std::string(kDepthLeafName));
}

using DocumentSourceExtensionOptimizableTestDeathTest = DocumentSourceExtensionOptimizableTest;
DEATH_TEST_F(DocumentSourceExtensionOptimizableTestDeathTest, ExpandExceedsMaxDepthFails, "519") {
    auto depth =
        host::DocumentSourceExtensionOptimizable::LiteParsedExpandable::kMaxExpansionDepth + 1;
    auto* rootParseNode =
        new sdk::ExtensionAggStageParseNodeAdapter(std::make_unique<DepthChainParseNode>(depth));
    AggStageParseNodeHandle rootHandle{rootParseNode, kTestCapability};

    BSONObj stageBson = createDummySpecFromStageName(makeRecursiveDepthName(depth));
    [[maybe_unused]] host::DocumentSourceExtensionOptimizable::LiteParsedExpandable lp(
        stageBson.firstElement(), std::move(rootHandle), _nss, LiteParserOptions{});
}

DEATH_TEST_REGEX_F(DocumentSourceExtensionOptimizableTestDeathTest,
                   ExpandAdjacentCycleFails,
                   "519.*Cycle detected during stage expansion for "
                   "stage.*\\$adjacentCycle.*\\$adjacentCycle -> \\$adjacentCycle") {
    auto* rootParseNode =
        new sdk::ExtensionAggStageParseNodeAdapter(std::make_unique<AdjacentCycleParseNode>());
    AggStageParseNodeHandle rootHandle{rootParseNode, kTestCapability};
    BSONObj stageBson = createDummySpecFromStageName(kAdjCycleName);

    [[maybe_unused]] host::DocumentSourceExtensionOptimizable::LiteParsedExpandable lp(
        stageBson.firstElement(), std::move(rootHandle), _nss, LiteParserOptions{});
}

DEATH_TEST_REGEX_F(DocumentSourceExtensionOptimizableTestDeathTest,
                   ExpandNonAdjacentCycleFails,
                   "519.*Cycle detected during stage expansion for "
                   "stage.*\\$nodeB.*\\$nodeB -> \\$nodeA -> \\$nodeB") {
    auto* rootParseNode =
        new sdk::ExtensionAggStageParseNodeAdapter(std::make_unique<NodeAParseNode>());
    AggStageParseNodeHandle rootHandle{rootParseNode, kTestCapability};
    BSONObj stageBson = createDummySpecFromStageName(kNodeAName);

    [[maybe_unused]] host::DocumentSourceExtensionOptimizable::LiteParsedExpandable lp(
        stageBson.firstElement(), std::move(rootHandle), _nss, LiteParserOptions{});
}

TEST_F(DocumentSourceExtensionOptimizableTest, ExpandSameStageOnDifferentBranchesSucceeds) {
    auto* rootParseNode = new sdk::ExtensionAggStageParseNodeAdapter(
        std::make_unique<TopSameNameChildrenParseNode>());
    AggStageParseNodeHandle rootHandle{rootParseNode, kTestCapability};
    BSONObj stageBson = createDummySpecFromStageName(kTopSameNameChildren);

    host::DocumentSourceExtensionOptimizable::LiteParsedExpandable lp(
        stageBson.firstElement(), std::move(rootHandle), _nss, LiteParserOptions{});

    const auto& expanded = lp.getExpandedPipeline();
    ASSERT_EQUALS(expanded.size(), 2);

    auto* first = dynamic_cast<host::DocumentSourceExtensionOptimizable::LiteParsedExpanded*>(
        expanded[0].get());
    auto* second = dynamic_cast<host::DocumentSourceExtensionOptimizable::LiteParsedExpanded*>(
        expanded[1].get());
    ASSERT_TRUE(first != nullptr);
    ASSERT_TRUE(second != nullptr);

    // Both leaves are the Transform leaf from TransformAggStageParseNode.
    ASSERT_EQ(first->getParseTimeName(), std::string(sdk::shared_test_stages::kTransformName));
    ASSERT_EQ(second->getParseTimeName(), std::string(sdk::shared_test_stages::kTransformName));
}

namespace {
static constexpr std::string_view kExpandToSearchName = "$expandToSearch";
static const BSONObj kSearchSpec = BSON(
    "$search" << BSON("index" << "default" << "text" << BSON("query" << "foo" << "path" << "a")));

class TransformAggStageParseNode : public sdk::AggStageParseNode {
public:
    TransformAggStageParseNode()
        : sdk::AggStageParseNode(sdk::shared_test_stages::kTransformName) {}

    static constexpr size_t kExpansionSize = 2;

    size_t getExpandedSize() const override {
        return kExpansionSize;
    }

    std::vector<VariantNodeHandle> expand() const override {
        std::vector<VariantNodeHandle> expanded;
        expanded.reserve(kExpansionSize);
        expanded.emplace_back(AggStageAstNodeHandle{
            new sdk::ExtensionAggStageAstNodeAdapter(
                std::make_unique<sdk::shared_test_stages::TransformAggStageAstNode>()),
            kTestCapability});
        expanded.emplace_back(AggStageAstNodeHandle{
            new sdk::ExtensionAggStageAstNodeAdapter(
                std::make_unique<sdk::shared_test_stages::SearchLikeSourceAggStageAstNode>()),
            kTestCapability});
        return expanded;
    }

    BSONObj getQueryShape(const sdk::QueryShapeOptsHandle& ctx) const override {
        return BSONObj();
    }

    std::unique_ptr<AggStageParseNode> clone() const override {
        return std::make_unique<TransformAggStageParseNode>();
    }

    static inline std::unique_ptr<sdk::AggStageParseNode> make() {
        return std::make_unique<TransformAggStageParseNode>();
    }
};

class SearchLikeSourceAggStageParseNode : public sdk::AggStageParseNode {
public:
    SearchLikeSourceAggStageParseNode()
        : sdk::AggStageParseNode(sdk::shared_test_stages::kSearchLikeSourceStageName) {}

    static constexpr size_t kExpansionSize = 2;

    size_t getExpandedSize() const override {
        return kExpansionSize;
    }

    std::vector<VariantNodeHandle> expand() const override {
        std::vector<VariantNodeHandle> expanded;
        expanded.reserve(kExpansionSize);
        expanded.emplace_back(AggStageAstNodeHandle{
            new sdk::ExtensionAggStageAstNodeAdapter(
                std::make_unique<sdk::shared_test_stages::SearchLikeSourceAggStageAstNode>()),
            kTestCapability});
        expanded.emplace_back(AggStageAstNodeHandle{
            new sdk::ExtensionAggStageAstNodeAdapter(
                std::make_unique<sdk::shared_test_stages::TransformAggStageAstNode>()),
            kTestCapability});
        return expanded;
    }

    BSONObj getQueryShape(const sdk::QueryShapeOptsHandle& ctx) const override {
        return BSONObj();
    }

    std::unique_ptr<AggStageParseNode> clone() const override {
        return std::make_unique<SearchLikeSourceAggStageParseNode>();
    }

    static inline std::unique_ptr<sdk::AggStageParseNode> make() {
        return std::make_unique<SearchLikeSourceAggStageParseNode>();
    }
};

class ExpandToSearchAggStageParseNode : public sdk::AggStageParseNode {
public:
    ExpandToSearchAggStageParseNode() : sdk::AggStageParseNode(kExpandToSearchName) {}

    static constexpr size_t kExpansionSize = 1;

    size_t getExpandedSize() const override {
        return kExpansionSize;
    }

    std::vector<VariantNodeHandle> expand() const override {
        std::vector<VariantNodeHandle> expanded;
        expanded.reserve(kExpansionSize);
        expanded.emplace_back(AggStageParseNodeHandle{
            new host::HostAggStageParseNodeAdapter(
                sdk::shared_test_stages::TransformHostParseNode::make(kSearchSpec),
                kTestCapability),
            kTestCapability});
        return expanded;
    }

    BSONObj getQueryShape(const sdk::QueryShapeOptsHandle& ctx) const override {
        return BSONObj();
    }

    std::unique_ptr<AggStageParseNode> clone() const override {
        return std::make_unique<ExpandToSearchAggStageParseNode>();
    }

    static inline std::unique_ptr<sdk::AggStageParseNode> make() {
        return std::make_unique<ExpandToSearchAggStageParseNode>();
    }
};

class SingleActionRequiredPrivilegesAggStageAstNode : public sdk::AggStageAstNode {
public:
    static constexpr std::string_view kName = "$singleAction";

    SingleActionRequiredPrivilegesAggStageAstNode() : sdk::AggStageAstNode(kName) {}

    BSONObj getProperties() const override {
        return BSON("requiredPrivileges" << BSON_ARRAY(BSON(
                        "resourcePattern" << "namespace"
                                          << "actions" << BSON_ARRAY(BSON("action" << "find")))));
    }

    std::unique_ptr<sdk::LogicalAggStage> promote(
        const ::MongoExtensionCatalogContext& catalogContext) const override {
        return std::make_unique<sdk::shared_test_stages::TransformLogicalAggStage>();
    }

    std::unique_ptr<AggStageAstNode> clone() const override {
        return std::make_unique<SingleActionRequiredPrivilegesAggStageAstNode>();
    }

    static inline std::unique_ptr<sdk::AggStageAstNode> make() {
        return std::make_unique<SingleActionRequiredPrivilegesAggStageAstNode>();
    }
};

class MultipleActionsRequiredPrivilegesAggStageAstNode : public sdk::AggStageAstNode {
public:
    static constexpr std::string_view kName = "$multipleActions";

    MultipleActionsRequiredPrivilegesAggStageAstNode() : sdk::AggStageAstNode(kName) {}

    BSONObj getProperties() const override {
        return BSON("requiredPrivileges" << BSON_ARRAY(BSON(
                        "resourcePattern" << "namespace"
                                          << "actions"
                                          << BSON_ARRAY(BSON("action" << "listIndexes")
                                                        << BSON("action" << "planCacheRead")))));
    }

    std::unique_ptr<sdk::LogicalAggStage> promote(
        const ::MongoExtensionCatalogContext& catalogContext) const override {
        return std::make_unique<sdk::shared_test_stages::TransformLogicalAggStage>();
    }

    std::unique_ptr<AggStageAstNode> clone() const override {
        return std::make_unique<MultipleActionsRequiredPrivilegesAggStageAstNode>();
    }

    static inline std::unique_ptr<sdk::AggStageAstNode> make() {
        return std::make_unique<MultipleActionsRequiredPrivilegesAggStageAstNode>();
    }
};

class MultipleRequiredPrivilegesAggStageAstNode : public sdk::AggStageAstNode {
public:
    static constexpr std::string_view kName = "$multiplePrivileges";

    MultipleRequiredPrivilegesAggStageAstNode() : sdk::AggStageAstNode(kName) {}

    BSONObj getProperties() const override {
        return BSON("requiredPrivileges" << BSON_ARRAY(
                        BSON("resourcePattern" << "namespace"
                                               << "actions" << BSON_ARRAY(BSON("action" << "find")))
                        << BSON("resourcePattern" << "namespace"
                                                  << "actions"
                                                  << BSON_ARRAY(BSON("action" << "indexStats")))));
    }

    std::unique_ptr<sdk::LogicalAggStage> promote(
        const ::MongoExtensionCatalogContext& catalogContext) const override {
        return std::make_unique<sdk::shared_test_stages::TransformLogicalAggStage>();
    }

    std::unique_ptr<AggStageAstNode> clone() const override {
        return std::make_unique<MultipleRequiredPrivilegesAggStageAstNode>();
    }

    static inline std::unique_ptr<sdk::AggStageAstNode> make() {
        return std::make_unique<MultipleRequiredPrivilegesAggStageAstNode>();
    }
};

class DatabaseRequiredPrivilegesAggStageAstNode : public sdk::AggStageAstNode {
public:
    static constexpr std::string_view kName = "$databasePrivilege";

    DatabaseRequiredPrivilegesAggStageAstNode() : sdk::AggStageAstNode(kName) {}

    BSONObj getProperties() const override {
        return BSON("requiredPrivileges" << BSON_ARRAY(BSON(
                        "resourcePattern" << "database"
                                          << "actions" << BSON_ARRAY(BSON("action" << "find")))));
    }

    std::unique_ptr<sdk::LogicalAggStage> promote(
        const ::MongoExtensionCatalogContext& catalogContext) const override {
        return std::make_unique<sdk::shared_test_stages::TransformLogicalAggStage>();
    }

    std::unique_ptr<AggStageAstNode> clone() const override {
        return std::make_unique<DatabaseRequiredPrivilegesAggStageAstNode>();
    }

    static inline std::unique_ptr<sdk::AggStageAstNode> make() {
        return std::make_unique<DatabaseRequiredPrivilegesAggStageAstNode>();
    }
};

class MultipleChildrenRequiredPrivilegesAggStageParseNode : public sdk::AggStageParseNode {
public:
    static constexpr std::string_view kName = "$multipleChildrenRequiredPrivileges";

    MultipleChildrenRequiredPrivilegesAggStageParseNode() : sdk::AggStageParseNode(kName) {}

    static constexpr size_t kExpansionSize = 6;

    size_t getExpandedSize() const override {
        return kExpansionSize;
    }

    std::vector<VariantNodeHandle> expand() const override {
        std::vector<VariantNodeHandle> expanded;
        expanded.reserve(kExpansionSize);
        expanded.emplace_back(AggStageParseNodeHandle{
            new host::HostAggStageParseNodeAdapter(
                sdk::shared_test_stages::TransformHostParseNode::make(kSearchSpec),
                kTestCapability),
            kTestCapability});
        expanded.emplace_back(AggStageAstNodeHandle{
            new sdk::ExtensionAggStageAstNodeAdapter(
                std::make_unique<SingleActionRequiredPrivilegesAggStageAstNode>()),
            kTestCapability});
        expanded.emplace_back(AggStageAstNodeHandle{
            new sdk::ExtensionAggStageAstNodeAdapter(
                std::make_unique<sdk::shared_test_stages::TransformAggStageAstNode>()),
            kTestCapability});
        expanded.emplace_back(AggStageAstNodeHandle{
            new sdk::ExtensionAggStageAstNodeAdapter(
                std::make_unique<MultipleActionsRequiredPrivilegesAggStageAstNode>()),
            kTestCapability});
        expanded.emplace_back(AggStageAstNodeHandle{
            new sdk::ExtensionAggStageAstNodeAdapter(
                std::make_unique<MultipleRequiredPrivilegesAggStageAstNode>()),
            kTestCapability});
        expanded.emplace_back(AggStageAstNodeHandle{
            new sdk::ExtensionAggStageAstNodeAdapter(
                std::make_unique<sdk::shared_test_stages::CustomPropertiesAstNode>(
                    BSON("position" << "none"))),
            kTestCapability});
        return expanded;
    }

    BSONObj getQueryShape(const sdk::QueryShapeOptsHandle& ctx) const override {
        return BSONObj();
    }

    std::unique_ptr<AggStageParseNode> clone() const override {
        return std::make_unique<MultipleChildrenRequiredPrivilegesAggStageParseNode>();
    }

    static inline std::unique_ptr<sdk::AggStageParseNode> make() {
        return std::make_unique<MultipleChildrenRequiredPrivilegesAggStageParseNode>();
    }
};

class EmptyActionsArrayRequiredPrivilegesAggStageAstNode : public sdk::AggStageAstNode {
public:
    static constexpr std::string_view kName = "$emptyActions";

    EmptyActionsArrayRequiredPrivilegesAggStageAstNode() : sdk::AggStageAstNode(kName) {}

    BSONObj getProperties() const override {
        return BSON("requiredPrivileges"
                    << BSON_ARRAY(BSON("resourcePattern" << "namespace"
                                                         << "actions" << BSONArray())));
    }

    std::unique_ptr<sdk::LogicalAggStage> promote(
        const ::MongoExtensionCatalogContext& catalogContext) const override {
        return std::make_unique<sdk::shared_test_stages::TransformLogicalAggStage>();
    }

    std::unique_ptr<AggStageAstNode> clone() const override {
        return std::make_unique<EmptyActionsArrayRequiredPrivilegesAggStageAstNode>();
    }

    static inline std::unique_ptr<sdk::AggStageAstNode> make() {
        return std::make_unique<EmptyActionsArrayRequiredPrivilegesAggStageAstNode>();
    }
};

class EmptyRequiredPrivilegesAggStageAstNode : public sdk::AggStageAstNode {
public:
    static constexpr std::string_view kName = "$emptyRequiredPrivileges";

    EmptyRequiredPrivilegesAggStageAstNode() : sdk::AggStageAstNode(kName) {}

    BSONObj getProperties() const override {
        return BSON("requiredPrivileges" << BSONArray());
    }

    std::unique_ptr<sdk::LogicalAggStage> promote(
        const ::MongoExtensionCatalogContext& catalogContext) const override {
        return std::make_unique<sdk::shared_test_stages::TransformLogicalAggStage>();
    }

    std::unique_ptr<AggStageAstNode> clone() const override {
        return std::make_unique<EmptyRequiredPrivilegesAggStageAstNode>();
    }

    static inline std::unique_ptr<sdk::AggStageAstNode> make() {
        return std::make_unique<EmptyRequiredPrivilegesAggStageAstNode>();
    }
};

static constexpr std::string_view kSourceName = "$sortKeySource";

class ValidateSortKeyMetadataExecStage : public sdk::ExecAggStageSource {
public:
    ValidateSortKeyMetadataExecStage() : sdk::ExecAggStageSource(kSourceName) {}

    ValidateSortKeyMetadataExecStage(std::string_view name, const mongo::BSONObj& arguments)
        : sdk::ExecAggStageSource(name) {}

    ExtensionGetNextResult getNext(const sdk::QueryExecutionContextHandle& execCtx,
                                   ::MongoExtensionExecAggStage* execStage) override {
        if (_currentIndex >= _documentsWithMetadata.size()) {
            return ExtensionGetNextResult::eof();
        }
        // Note, here we can create the result as a byte view, since this stage guarantees to keep
        // the results valid.
        auto documentResult =
            ExtensionBSONObj::makeAsByteView(_documentsWithMetadata[_currentIndex].first);
        auto metadataResult =
            ExtensionBSONObj::makeAsByteView(_documentsWithMetadata[_currentIndex++].second);
        return ExtensionGetNextResult::advanced(std::move(documentResult),
                                                std::move(metadataResult));
    }
    // Allow this to be public for visibility in unit tests.
    UnownedExecAggStageHandle& _getSource() override {
        return sdk::ExecAggStageSource::_getSource();
    }
    BSONObj explain(const sdk::QueryExecutionContextHandle&,
                    ::MongoExtensionExplainVerbosity verbosity) const override {
        return BSONObj();
    }
    void open() override {}
    void reopen() override {}
    void close() override {}

    static inline auto getInputResults() {
        return _documentsWithMetadata;
    }

    static inline std::unique_ptr<sdk::ExecAggStageSource> make() {
        return std::make_unique<ValidateSortKeyMetadataExecStage>();
    }

private:
    static inline const std::vector<std::pair<BSONObj, BSONObj>> _documentsWithMetadata = {
        {BSON("_id" << 1 << "field1" << "val1"),
         BSON("$sortKey" << BSON("val1" << 5.0))},  // SingleElement $sortKey.
        {BSON("_id" << 2 << "field2" << "val2"),
         BSON("$sortKey" << BSON("val1" << 1.0 << "val2"
                                        << 2.0))},  // MultiElement $sortKey passed in a obj type.
        {BSON("_id" << 3 << "field3" << "val3"),
         BSON("$sortKey" << BSON_ARRAY(3.0
                                       << 4.0))},  // MultiElement $sortKey passed in a array type.
        {BSON("_id" << 4 << "field4" << "val4"), BSON("$sortKey" << BSONObj())},  // Empty $sortKey.
        {BSON("_id" << 4 << "field4" << "val4"),
         BSON("$sortKey" << 1.0)}};  // $sortKey is not an obj.
    size_t _currentIndex = 0;
};

DEFAULT_LOGICAL_STAGE(ValidateSortKeyMetadata);

class ValidateSortKeyMetadataAstStage
    : public sdk::TestAstNode<ValidateSortKeyMetadataLogicalStage> {
public:
    ValidateSortKeyMetadataAstStage()
        : sdk::TestAstNode<ValidateSortKeyMetadataLogicalStage>(kSourceName, BSONObj()) {}

    std::unique_ptr<sdk::AggStageAstNode> clone() const override {
        return make();
    }

    static inline std::unique_ptr<sdk::AggStageAstNode> make() {
        return std::make_unique<ValidateSortKeyMetadataAstStage>();
    }
};
}  // namespace

TEST_F(DocumentSourceExtensionOptimizableTest, TransformAstNodeWithDefaultGetPropertiesSucceeds) {
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        sdk::shared_test_stages::TransformAggStageAstNode::make());
    auto handle = AggStageAstNodeHandle{astNode, kTestCapability};

    host::DocumentSourceExtensionOptimizable::LiteParsedExpanded lp(
        std::string(sdk::shared_test_stages::kTransformName), std::move(handle), _nss);
    ASSERT_FALSE(lp.isInitialSource());
    ASSERT_FALSE(lp.requiresAuthzChecks());
    ASSERT_EQUALS(lp.requiredPrivileges(/*isMongos=*/false, /*bypassDocumentValidation=*/false),
                  PrivilegeVector{});
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       TransformParseNodeInheritsDefaultGetPropertiesFromAstNode) {
    auto parseNode = new sdk::ExtensionAggStageParseNodeAdapter(
        sdk::shared_test_stages::TransformAggStageParseNode::make());
    auto handle = AggStageParseNodeHandle{parseNode, kTestCapability};
    BSONObj stageBson = createDummySpecFromStageName(sdk::shared_test_stages::kTransformName);

    host::DocumentSourceExtensionOptimizable::LiteParsedExpandable lp(
        stageBson.firstElement(), std::move(handle), _nss, LiteParserOptions{});
    ASSERT_FALSE(lp.isInitialSource());
    ASSERT_FALSE(lp.requiresAuthzChecks());
    ASSERT_EQUALS(lp.requiredPrivileges(/*isMongos=*/false, /*bypassDocumentValidation=*/false),
                  PrivilegeVector{});
}

TEST_F(DocumentSourceExtensionOptimizableTest, TransformAggStageAstNodeSucceeds) {
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        sdk::shared_test_stages::TransformAggStageAstNode::make());
    auto handle = AggStageAstNodeHandle{astNode, kTestCapability};

    host::DocumentSourceExtensionOptimizable::LiteParsedExpanded lp(
        std::string(sdk::shared_test_stages::kTransformName), std::move(handle), _nss);
    ASSERT_FALSE(lp.isInitialSource());
}

TEST_F(DocumentSourceExtensionOptimizableTest, SearchLikeSourceAggStageAstNode) {
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        sdk::shared_test_stages::SearchLikeSourceAggStageAstNode::make());
    auto handle = AggStageAstNodeHandle{astNode, kTestCapability};

    host::DocumentSourceExtensionOptimizable::LiteParsedExpanded lp(
        std::string(sdk::shared_test_stages::kSearchLikeSourceStageName), std::move(handle), _nss);
    ASSERT_TRUE(lp.isInitialSource());
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       LiteParsedExpandedIsRankedStageWithSortKeyInProvidedMetadataFields) {
    auto lp = makeLiteParsedExpandedFromProperties(
        BSON("providedMetadataFields" << BSON_ARRAY("sortKey")), "$rankedStage");
    ASSERT_TRUE(lp.isRankedStage());
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       LiteParsedExpandedIsNotRankedStageWithSearchScoreInProvidedMetadataFields) {
    auto lp = makeLiteParsedExpandedFromProperties(
        BSON("providedMetadataFields" << BSON_ARRAY("searchScore")), "$nonRankedStage");
    ASSERT_FALSE(lp.isRankedStage());
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       LiteParsedExpandedIsNotRankedStageWithEmptyProvidedMetadataFields) {
    auto lp = makeLiteParsedExpandedFromProperties(BSON("providedMetadataFields" << BSONArray()),
                                                   "$emptyStage");
    ASSERT_FALSE(lp.isRankedStage());
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       LiteParsedExpandedIsNotRankedStageWithOmittedProvidedMetadataFields) {
    auto lp = makeLiteParsedExpandedFromProperties(BSONObj(), "$noProvidedStage");
    ASSERT_FALSE(lp.isRankedStage());
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       LiteParsedExpandedIsScoredStageWithSearchScoreInProvidedMetadataFields) {
    auto lp = makeLiteParsedExpandedFromProperties(
        BSON("providedMetadataFields" << BSON_ARRAY("searchScore")), "$scoredStage");
    ASSERT_TRUE(lp.isScoredStage());
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       LiteParsedExpandedIsScoredStageWithVectorSearchScoreInProvidedMetadataFields) {
    auto lp = makeLiteParsedExpandedFromProperties(
        BSON("providedMetadataFields" << BSON_ARRAY("vectorSearchScore")), "$vectorScoredStage");
    ASSERT_TRUE(lp.isScoredStage());
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       LiteParsedExpandedIsNotScoredStageWithSortKeyInProvidedMetadataFields) {
    auto lp = makeLiteParsedExpandedFromProperties(
        BSON("providedMetadataFields" << BSON_ARRAY("sortKey")), "$nonScoredStage");
    ASSERT_FALSE(lp.isScoredStage());
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       LiteParsedExpandedIsNotScoredStageWithEmptyProvidedMetadataFields) {
    auto lp = makeLiteParsedExpandedFromProperties(BSON("providedMetadataFields" << BSONArray()),
                                                   "$emptyStage");
    ASSERT_FALSE(lp.isScoredStage());
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       LiteParsedExpandedIsNotScoredStageWithOmittedProvidedMetadataFields) {
    auto lp = makeLiteParsedExpandedFromProperties(BSONObj(), "$omittedStage");
    ASSERT_FALSE(lp.isScoredStage());
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       LiteParsedExpandedIsScoreDetailsStageWithScoreDetailsInProvidedMetadataFields) {
    auto lp = makeLiteParsedExpandedFromProperties(
        BSON("providedMetadataFields" << BSON_ARRAY("scoreDetails")), "$scoreDetailsStage");
    ASSERT_TRUE(lp.isScoreDetailsStage());
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       LiteParsedExpandedIsScoreDetailsStageWithSearchScoreDetailsInProvidedMetadataFields) {
    auto lp = makeLiteParsedExpandedFromProperties(
        BSON("providedMetadataFields" << BSON_ARRAY("searchScoreDetails")),
        "$searchScoreDetailsStage");
    ASSERT_TRUE(lp.isScoreDetailsStage());
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       LiteParsedExpandedIsNotScoreDetailsStageWithSearchScoreInProvidedMetadataFields) {
    auto lp = makeLiteParsedExpandedFromProperties(
        BSON("providedMetadataFields" << BSON_ARRAY("searchScore")), "$nonScoreDetailsStage");
    ASSERT_FALSE(lp.isScoreDetailsStage());
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       LiteParsedExpandedIsNotScoreDetailsStageWithOmittedProvidedMetadataFields) {
    auto lp = makeLiteParsedExpandedFromProperties(BSONObj(), "$omittedStage");
    ASSERT_FALSE(lp.isScoreDetailsStage());
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       LiteParsedExpandedIsSelectionStageWhenIsSelectionStageTrue) {
    auto lp =
        makeLiteParsedExpandedFromProperties(BSON("isSelectionStage" << true), "$selectionStage");
    ASSERT_TRUE(lp.isSelectionStage());
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       LiteParsedExpandedIsNotSelectionStageWhenIsSelectionStageFalse) {
    auto lp = makeLiteParsedExpandedFromProperties(BSON("isSelectionStage" << false),
                                                   "$nonSelectionStage");
    ASSERT_FALSE(lp.isSelectionStage());
}

class LiteParsedOverridesPolicyRegistryTest : public DocumentSourceExtensionOptimizableTest {
protected:
    // Registers 'name's server-defined counterpart (a stub legacy fallback parser) carrying the
    // same policy a real search-like built-in declares, and schedules it for unregistration at
    // teardown.
    void registerServerDefinedCounterpartWithOverrides(const std::string& name) {
        _registeredNames.push_back(name);
        LiteParsedDocumentSource::registerFallbackParser(
            name,
            nullptr,
            {.parser =
                 [](const NamespaceString&, const BSONElement&, const LiteParserOptions&) {
                     return std::unique_ptr<LiteParsedDocumentSource>{};
                 },
             .liteParsedOverridesPolicy = {.bypassQuerySettingsRejection = true,
                                           .isSearchStage = true}});
    }

    void tearDown() override {
        for (const auto& name : _registeredNames) {
            LiteParsedDocumentSource::unregisterParser_forTest(name);
        }
        DocumentSourceExtensionOptimizableTest::tearDown();
    }

private:
    std::vector<std::string> _registeredNames;
};

TEST_F(DocumentSourceExtensionOptimizableTest, LiteParsedExpandedCanRunOnTimeseriesWhenDeclared) {
    auto lp = makeLiteParsedExpandedFromProperties(BSON("canRunOnTimeseries" << true), "$tsStage");
    ASSERT_TRUE(lp.constraints().canRunOnTimeseries);
}

TEST_F(DocumentSourceExtensionOptimizableTest, LiteParsedExpandedCannotRunOnTimeseriesByDefault) {
    auto lp = makeLiteParsedExpandedFromProperties(BSONObj(), "$nonTsStage");
    ASSERT_FALSE(lp.constraints().canRunOnTimeseries);
}

TEST_F(LiteParsedOverridesPolicyRegistryTest,
       LiteParsedOverridesPolicyIsKeyedOnPublicStageNameNotExpandedStageName) {
    const std::string publicName = "$liteParsedOverridesPolicyTestStage";
    registerServerDefinedCounterpartWithOverrides(publicName);

    auto expandable = makeLiteParsedExpandableFromPropertiesList({BSONObj()}, publicName);
    ASSERT_TRUE(expandable.isSearchStage());
    ASSERT_TRUE(expandable.shouldBypassQuerySettingsRejection());

    // The expanded stage's own name differs from the public name, but it must inherit the policy.
    auto expanded = expandable.getExpandedPipeline();
    ASSERT_EQ(expanded.size(), 1u);
    ASSERT_NE(expanded.front()->getParseTimeName(), publicName);
    ASSERT_TRUE(expanded.front()->isSearchStage());
    ASSERT_TRUE(expanded.front()->shouldBypassQuerySettingsRejection());
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       LiteParsedExpandableWithoutServerDefinedCounterpartHasNoPolicy) {
    // A stage with no registered fallback parser has no server-defined counterpart, so it gets no
    // server-supplied LiteParsed overrides, at either representation.
    auto expandable =
        makeLiteParsedExpandableFromPropertiesList({BSONObj()}, "$noServerDefinedCounterpartStage");
    ASSERT_FALSE(expandable.isSearchStage());
    ASSERT_FALSE(expandable.shouldBypassQuerySettingsRejection());

    auto expanded = expandable.getExpandedPipeline();
    ASSERT_EQ(expanded.size(), 1u);
    ASSERT_FALSE(expanded.front()->isSearchStage());
    ASSERT_FALSE(expanded.front()->shouldBypassQuerySettingsRejection());
}

TEST_F(LiteParsedOverridesPolicyRegistryTest,
       LiteParsedOverridesPolicySurvivesDesugarWhenExpandedStageNameDiffers) {
    // A built-in registers a legacy fallback with a policy under its public name, and an extension
    // primary for that same name expands into an AST node with a *different* name. This mirrors a
    // real extension replacement such as $search -> $_extensionSearch.
    const std::string publicName = "$liteParsedOverridesDesugarTestStage";

    registerServerDefinedCounterpartWithOverrides(publicName);

    LiteParsedDocumentSource::registerParser(
        publicName,
        {.parser = [publicName](const NamespaceString& nss,
                                const BSONElement& spec,
                                const LiteParserOptions& options)
             -> std::unique_ptr<LiteParsedDocumentSource> {
             auto parseNode = new sdk::ExtensionAggStageParseNodeAdapter(
                 std::make_unique<MultiCustomPropertiesParseNode>(std::vector<BSONObj>{BSONObj()},
                                                                  publicName));
             return std::make_unique<
                 host::DocumentSourceExtensionOptimizable::LiteParsedExpandable>(
                 spec, AggStageParseNodeHandle{parseNode, kTestCapability}, nss, options);
         },
         .fromExtension = true,
         .allowedWithApiStrict = AllowedWithApiStrict::kNeverInVersion1,
         .allowedWithClientType = AllowedWithClientType::kAny});

    std::vector<BSONObj> stages = {BSON(publicName << BSONObj())};
    LiteParsedPipeline lpp(_nss, stages);
    lpp.makeOwned();

    // Pre-desugar: the user-facing stage is classified by its public name.
    ASSERT_TRUE(lpp.hasSearchStage());
    ASSERT_TRUE(lpp.shouldBypassQuerySettingsRejection());

    // Post-desugar: the user-facing stage is replaced by its expanded child, whose AST node name
    // differs from the public name. The policy must survive the desugar, so both representations
    // agree.
    LiteParsedDesugarer::desugar(&lpp, /*ifrContext=*/nullptr);
    ASSERT_TRUE(lpp.hasSearchStage());
    ASSERT_TRUE(lpp.shouldBypassQuerySettingsRejection());
}

TEST(LiteParsedDocumentSourceLiteParsedOverridesPolicyTest,
     ListSearchIndexesFallbackDeclaresLiteParsedOverridesPolicy) {
    // The built-in $listSearchIndexes registers its legacy fallback with the server-owned policy an
    // extension replacement inherits: the legacy $listSearchIndexes is a search stage that bypasses
    // query-settings rejection. Guards against the registration silently losing the policy.
    const auto policy =
        LiteParsedDocumentSource::getLiteParsedOverridesPolicy("$listSearchIndexes");
    ASSERT_TRUE(policy.isSearchStage);
    ASSERT_TRUE(policy.bypassQuerySettingsRejection);
}

// LiteParsedExpandable's pipeline-level checks must reflect every expanded stage, not just the
// first; that is what classifies $search/$vectorSearch ([<producer>, idLookup]) correctly.

TEST_F(DocumentSourceExtensionOptimizableTest,
       LiteParsedExpandableIsSelectionStageOnlyWhenAllExpandedStagesAreSelection) {
    const BSONObj selection = BSON("isSelectionStage" << true);
    const BSONObj nonSelection = BSON("isSelectionStage" << false);

    // All expanded stages are selection -> the expandable is a selection stage.
    ASSERT_TRUE(
        makeLiteParsedExpandableFromPropertiesList({selection, selection}).isSelectionStage());

    // A non-selection stage anywhere in the expansion disqualifies it, even when the first
    // expanded stage is selection.
    ASSERT_FALSE(
        makeLiteParsedExpandableFromPropertiesList({selection, nonSelection}).isSelectionStage());
    ASSERT_FALSE(
        makeLiteParsedExpandableFromPropertiesList({nonSelection, selection}).isSelectionStage());
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       LiteParsedExpandableCanRunOnTimeseriesOnlyWhenAllExpandedStagesCan) {
    const BSONObj canRun = BSON("canRunOnTimeseries" << true);
    const BSONObj cannotRun = BSON("canRunOnTimeseries" << false);

    ASSERT_TRUE(makeLiteParsedExpandableFromPropertiesList({canRun, canRun})
                    .constraints()
                    .canRunOnTimeseries);
    // A stage that cannot run on timeseries anywhere in the expansion disqualifies it.
    ASSERT_FALSE(makeLiteParsedExpandableFromPropertiesList({canRun, cannotRun})
                     .constraints()
                     .canRunOnTimeseries);
    ASSERT_FALSE(makeLiteParsedExpandableFromPropertiesList({cannotRun, canRun})
                     .constraints()
                     .canRunOnTimeseries);
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       LiteParsedExpandableIsRankedStageWhenAnyExpandedStageIsRanked) {
    const BSONObj ranked = BSON("providedMetadataFields" << BSON_ARRAY("sortKey"));
    const BSONObj nonRanked = BSON("providedMetadataFields" << BSON_ARRAY("searchScore"));

    ASSERT_FALSE(
        makeLiteParsedExpandableFromPropertiesList({nonRanked, nonRanked}).isRankedStage());
    // Ranked even when only a non-front expanded stage produces the sort key -- mirrors an
    // extension that desugars to [<transform>, <$sort-like producer>].
    ASSERT_TRUE(makeLiteParsedExpandableFromPropertiesList({nonRanked, ranked}).isRankedStage());
    ASSERT_TRUE(makeLiteParsedExpandableFromPropertiesList({ranked, nonRanked}).isRankedStage());
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       LiteParsedExpandableIsScoredStageWhenAnyExpandedStageIsScored) {
    const BSONObj scored = BSON("providedMetadataFields" << BSON_ARRAY("searchScore"));
    const BSONObj nonScored = BSON("providedMetadataFields" << BSON_ARRAY("sortKey"));

    ASSERT_FALSE(
        makeLiteParsedExpandableFromPropertiesList({nonScored, nonScored}).isScoredStage());
    // Scored even when only a non-front expanded stage produces the score metadata.
    ASSERT_TRUE(makeLiteParsedExpandableFromPropertiesList({nonScored, scored}).isScoredStage());
    ASSERT_TRUE(makeLiteParsedExpandableFromPropertiesList({scored, nonScored}).isScoredStage());
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       LiteParsedExpandableIsScoreDetailsStageWhenAnyExpandedStageIsScoreDetails) {
    const BSONObj scoreDetails = BSON("providedMetadataFields" << BSON_ARRAY("scoreDetails"));
    const BSONObj nonScoreDetails = BSON("providedMetadataFields" << BSON_ARRAY("searchScore"));

    ASSERT_FALSE(makeLiteParsedExpandableFromPropertiesList({nonScoreDetails, nonScoreDetails})
                     .isScoreDetailsStage());
    // scoreDetails even when only a non-front expanded stage produces the scoreDetails metadata.
    ASSERT_TRUE(makeLiteParsedExpandableFromPropertiesList({nonScoreDetails, scoreDetails})
                    .isScoreDetailsStage());
    ASSERT_TRUE(makeLiteParsedExpandableFromPropertiesList({scoreDetails, nonScoreDetails})
                    .isScoreDetailsStage());
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       TransformAggStageParseNodeInheritsInitialSourceFromFirstAstNode) {
    auto parseNode = new sdk::ExtensionAggStageParseNodeAdapter(TransformAggStageParseNode::make());
    auto handle = AggStageParseNodeHandle{parseNode, kTestCapability};
    BSONObj stageBson = createDummySpecFromStageName(sdk::shared_test_stages::kTransformName);

    host::DocumentSourceExtensionOptimizable::LiteParsedExpandable lp(
        stageBson.firstElement(), std::move(handle), _nss, LiteParserOptions{});
    ASSERT_FALSE(lp.isInitialSource());
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       SearchLikeSourceAggStageParseNodeInheritsInitialSourceFromFirstAstNode) {
    auto parseNode =
        new sdk::ExtensionAggStageParseNodeAdapter(SearchLikeSourceAggStageParseNode::make());
    auto handle = AggStageParseNodeHandle{parseNode, kTestCapability};
    BSONObj stageBson =
        createDummySpecFromStageName(sdk::shared_test_stages::kSearchLikeSourceStageName);

    host::DocumentSourceExtensionOptimizable::LiteParsedExpandable lp(
        stageBson.firstElement(), std::move(handle), _nss, LiteParserOptions{});
    ASSERT_TRUE(lp.isInitialSource());
}

TEST_F(DocumentSourceExtensionOptimizableTest, ExpandToMatchParseNodeInheritsPropertiesFromMatch) {
    auto parseNode = new sdk::ExtensionAggStageParseNodeAdapter(
        std::make_unique<sdk::shared_test_stages::ExpandToHostParseParseNode>());
    auto handle = AggStageParseNodeHandle{parseNode, kTestCapability};
    BSONObj stageBson =
        createDummySpecFromStageName(sdk::shared_test_stages::kExpandToHostParseName);

    host::DocumentSourceExtensionOptimizable::LiteParsedExpandable lp(
        stageBson.firstElement(), std::move(handle), _nss, LiteParserOptions{});
    ASSERT_FALSE(lp.isInitialSource());
    ASSERT_FALSE(lp.requiresAuthzChecks());
    ASSERT_EQUALS(lp.requiredPrivileges(/*isMongos=*/false, /*bypassDocumentValidation=*/false),
                  PrivilegeVector{});
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       ExpandToSearchParseNodeInheritsPropertiesFromSearch) {
    auto parseNode = new sdk::ExtensionAggStageParseNodeAdapter(
        std::make_unique<ExpandToSearchAggStageParseNode>());
    auto handle = AggStageParseNodeHandle{parseNode, kTestCapability};
    BSONObj stageBson = createDummySpecFromStageName(kExpandToSearchName);

    host::DocumentSourceExtensionOptimizable::LiteParsedExpandable lp(
        stageBson.firstElement(), std::move(handle), _nss, LiteParserOptions{});
    ASSERT_TRUE(lp.isInitialSource());

    auto privileges = lp.requiredPrivileges(/*isMongos=*/false, /*bypassDocumentValidation=*/false);
    ASSERT_EQ(privileges.size(), 1);

    const auto& privilege = privileges.front();
    ASSERT_TRUE(privilege.getResourcePattern().isExactNamespacePattern());
    ASSERT_EQ(privilege.getResourcePattern().ns(), _nss);

    const auto& actions = privilege.getActions();
    ASSERT_EQ(actions.getActionsAsStringDatas().size(), 1);
    ASSERT_TRUE(actions.contains(ActionType::find));

    ASSERT_TRUE(lp.requiresAuthzChecks());
}

TEST_F(DocumentSourceExtensionOptimizableTest, EmptyRequiredPrivilegesAstNodeSucceeds) {
    auto astNode =
        new sdk::ExtensionAggStageAstNodeAdapter(EmptyRequiredPrivilegesAggStageAstNode::make());
    auto handle = AggStageAstNodeHandle{astNode, kTestCapability};

    host::DocumentSourceExtensionOptimizable::LiteParsedExpanded lp(
        std::string(EmptyRequiredPrivilegesAggStageAstNode::kName), std::move(handle), _nss);

    ASSERT_EQUALS(lp.requiredPrivileges(/*isMongos=*/false, /*bypassDocumentValidation=*/false),
                  PrivilegeVector{});
    ASSERT_FALSE(lp.requiresAuthzChecks());
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       SingleRequiredPrivilegesAstNodeProducesFindPrivilege) {
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        SingleActionRequiredPrivilegesAggStageAstNode::make());
    auto handle = AggStageAstNodeHandle{astNode, kTestCapability};

    host::DocumentSourceExtensionOptimizable::LiteParsedExpanded lp(
        std::string(SingleActionRequiredPrivilegesAggStageAstNode::kName), std::move(handle), _nss);

    auto privileges = lp.requiredPrivileges(/*isMongos=*/false, /*bypassDocumentValidation=*/false);
    ASSERT_EQ(privileges.size(), 1);

    const auto& privilege = privileges.front();
    ASSERT_TRUE(privilege.getResourcePattern().isExactNamespacePattern());
    ASSERT_EQ(privilege.getResourcePattern().ns(), _nss);

    const auto& actions = privilege.getActions();
    ASSERT_EQ(actions.getActionsAsStringDatas().size(), 1);
    ASSERT_TRUE(actions.contains(ActionType::find));

    ASSERT_TRUE(lp.requiresAuthzChecks());
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       MultipleActionsRequiredPrivilegesAstNodeProducesUnionOfActions) {
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        MultipleActionsRequiredPrivilegesAggStageAstNode::make());
    auto handle = AggStageAstNodeHandle{astNode, kTestCapability};

    host::DocumentSourceExtensionOptimizable::LiteParsedExpanded lp(
        std::string(MultipleActionsRequiredPrivilegesAggStageAstNode::kName),
        std::move(handle),
        _nss);

    auto privileges = lp.requiredPrivileges(/*isMongos=*/false, /*bypassDocumentValidation=*/false);
    ASSERT_EQ(privileges.size(), 1);

    const auto& privilege = privileges.front();
    ASSERT_TRUE(privilege.getResourcePattern().isExactNamespacePattern());
    ASSERT_EQ(privilege.getResourcePattern().ns(), _nss);

    const auto& actions = privilege.getActions();
    ASSERT_EQ(actions.getActionsAsStringDatas().size(), 2);
    ASSERT_TRUE(actions.contains(ActionType::listIndexes));
    ASSERT_TRUE(actions.contains(ActionType::planCacheRead));

    ASSERT_TRUE(lp.requiresAuthzChecks());
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       MultipleRequiredPrivilegesAstNodeProducesUnionOfPrivileges) {
    auto astNode =
        new sdk::ExtensionAggStageAstNodeAdapter(MultipleRequiredPrivilegesAggStageAstNode::make());
    auto handle = AggStageAstNodeHandle{astNode, kTestCapability};

    host::DocumentSourceExtensionOptimizable::LiteParsedExpanded lp(
        std::string(MultipleRequiredPrivilegesAggStageAstNode::kName), std::move(handle), _nss);

    auto privileges = lp.requiredPrivileges(/*isMongos=*/false, /*bypassDocumentValidation=*/false);
    ASSERT_EQ(privileges.size(), 1);

    const auto& privilege = privileges.front();
    ASSERT_TRUE(privilege.getResourcePattern().isExactNamespacePattern());
    ASSERT_EQ(privilege.getResourcePattern().ns(), _nss);

    const auto& actions = privilege.getActions();
    ASSERT_EQ(actions.getActionsAsStringDatas().size(), 2);
    ASSERT_TRUE(actions.contains(ActionType::find));
    ASSERT_TRUE(actions.contains(ActionType::indexStats));

    ASSERT_TRUE(lp.requiresAuthzChecks());
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       DatabaseRequiredPrivilegesAstNodeProducesDatabasePrivilege) {
    auto astNode =
        new sdk::ExtensionAggStageAstNodeAdapter(DatabaseRequiredPrivilegesAggStageAstNode::make());
    auto handle = AggStageAstNodeHandle{astNode, kTestCapability};

    host::DocumentSourceExtensionOptimizable::LiteParsedExpanded lp(
        std::string(DatabaseRequiredPrivilegesAggStageAstNode::kName), std::move(handle), _nss);

    auto privileges = lp.requiredPrivileges(/*isMongos=*/false, /*bypassDocumentValidation=*/false);
    ASSERT_EQ(privileges.size(), 1);

    const auto& privilege = privileges.front();
    ASSERT_TRUE(privilege.getResourcePattern().isDatabasePattern());
    ASSERT_EQ(privilege.getResourcePattern().dbNameToMatch(), _nss.dbName());

    const auto& actions = privilege.getActions();
    ASSERT_EQ(actions.getActionsAsStringDatas().size(), 1);
    ASSERT_TRUE(actions.contains(ActionType::find));

    ASSERT_TRUE(lp.requiresAuthzChecks());
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       ExpandableToMultipleMixedChildrenUnionsRequiredPrivileges) {
    // Build the parse node that expands to:
    //   1) Host node (e.g., $search via TransformHostParseNode(kSearchSpec)) -> find
    //   2) SingleActionRequiredPrivilegesAggStageAstNode -> find
    //   3) TransformAggStageAstNode -> no privileges
    //   4) MultipleActionsRequiredPrivilegesAggStageAstNode -> find, listIndexes, planCacheRead
    //   6) MultipleChildrenRequiredPrivilegesAggStageParseNode -> find, indexStats
    //   6) NonePosAggStageAstNode -> no privileges
    auto parseNode = new sdk::ExtensionAggStageParseNodeAdapter(
        MultipleChildrenRequiredPrivilegesAggStageParseNode::make());
    auto handle = AggStageParseNodeHandle{parseNode, kTestCapability};
    BSONObj stageBson =
        createDummySpecFromStageName(MultipleChildrenRequiredPrivilegesAggStageParseNode::kName);

    host::DocumentSourceExtensionOptimizable::LiteParsedExpandable lp(
        stageBson.firstElement(), std::move(handle), _nss, LiteParserOptions{});

    auto privileges = lp.requiredPrivileges(/*isMongos=*/false, /*bypassDocumentValidation=*/false);

    ASSERT_EQ(privileges.size(), 1);

    const auto& privilege = privileges.front();
    ASSERT_TRUE(privilege.getResourcePattern().isExactNamespacePattern());
    ASSERT_EQ(privilege.getResourcePattern().ns(), _nss);

    const auto& actions = privilege.getActions();
    ASSERT_EQ(actions.getActionsAsStringDatas().size(), 4);
    ASSERT_TRUE(actions.contains(ActionType::find));
    ASSERT_TRUE(actions.contains(ActionType::listIndexes));
    ASSERT_TRUE(actions.contains(ActionType::planCacheRead));
    ASSERT_TRUE(actions.contains(ActionType::indexStats));

    ASSERT_TRUE(lp.requiresAuthzChecks());
}

DEATH_TEST_F(DocumentSourceExtensionOptimizableTestDeathTest,
             EmptyActionsArrayRequiredPrivilegesAggStageAstNodeFails,
             "519") {
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        EmptyActionsArrayRequiredPrivilegesAggStageAstNode::make());
    auto handle = AggStageAstNodeHandle{astNode, kTestCapability};

    // The empty-actions rule is enforced by the IDL validator on the privilege's actions field,
    // which trips while the node's properties are parsed.
    [[maybe_unused]] host::DocumentSourceExtensionOptimizable::LiteParsedExpanded lp(
        std::string(EmptyActionsArrayRequiredPrivilegesAggStageAstNode::kName),
        std::move(handle),
        _nss);
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       ShouldPropagateValidGetNextResultsForTransformExtensionStage) {
    // Create the $documents stage with test data. $documents is a source stage.
    auto docSourcesList = DocumentSourceDocuments::createFromBson(
        BSON("$documents" << BSON_ARRAY(BSON("sourceField" << 1)
                                        << BSON("sourceField" << 2) << BSON("sourceField" << 3)
                                        << BSON("sourceField" << 4) << BSON("sourceField" << 5)))
            .firstElement(),
        getExpCtx());

    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        sdk::shared_test_stages::AddFruitsToDocumentsAstNode::make());
    auto astHandle = AggStageAstNodeHandle(astNode, kTestCapability);

    auto optimizable =
        host::DocumentSourceExtensionOptimizable::create(getExpCtx(), std::move(astHandle));

    // Stitch the document sources returned by DocumentSourceDocuments::createFromBson(...) before
    // stitching it with the extension stage.
    std::vector<boost::intrusive_ptr<exec::agg::Stage>> stages;
    for (auto& docSource : docSourcesList) {
        stages.push_back(exec::agg::buildStage(docSource));
    }

    // The document sources are stitched in this order: queue -> project -> unwind -> replaceRoot.
    for (size_t i = 1; i < stages.size(); ++i) {
        exec::agg::MockStage::setSource_forTest(stages[i], stages[i - 1].get());
    }

    // Tests that exec::agg::ExtensionStage::setSource() correctly overrides
    // exec::agg::Stage::setSource() and sets the source stage for the transform extension stage.
    auto extensionStage = exec::agg::buildStageAndStitch(optimizable, stages.back().get());

    // See sdk::shared_test_stages::TransformExecAggStage for the full expected test document suite.
    std::vector<BSONObj> expectedTransforms = {
        BSON("_id" << 1 << "apples" << "red"),
        BSON("_id" << 2 << "oranges" << 5),
        BSON("_id" << 3 << "bananas" << false),
        BSON("_id" << 4 << "tropical fruits" << BSON_ARRAY("rambutan" << "durian" << "lychee")),
        BSON("_id" << 5 << "pie" << 3.14159)};

    // Verify all documents are transformed correctly.
    for (int i = 1; i <= 5; ++i) {
        auto next = extensionStage->getNext();
        ASSERT_TRUE(next.isAdvanced());
        BSONObj docToBson = next.releaseDocument().toBson();

        // Verify transformation added the expected fields.
        ASSERT_TRUE(docToBson.hasField("existingDoc"));
        ASSERT_TRUE(docToBson.hasField("addedFields"));

        // Verify the source document was preserved in "existingDoc".
        ASSERT_BSONOBJ_EQ(docToBson.getObjectField("existingDoc"), BSON("sourceField" << i));

        // Verify the transformed fields match the expected values.
        ASSERT_BSONOBJ_EQ(docToBson.getObjectField("addedFields"), expectedTransforms[i - 1]);
    }

    // Verify that the next result after all the documents have been exhausted has a status of EOF.
    ASSERT_TRUE(extensionStage->getNext().isEOF());
}

TEST_F(
    DocumentSourceExtensionOptimizableTest,
    ShouldPropagateValidGetNextResultsForTransformExtensionStageWithSourceAsTransformExtensionStage) {
    // Create the $documents stage with test data. $documents is a source stage.
    auto docSourcesList = DocumentSourceDocuments::createFromBson(
        BSON("$documents" << BSON_ARRAY(BSON("sourceField" << 1)
                                        << BSON("sourceField" << 2) << BSON("sourceField" << 3)
                                        << BSON("sourceField" << 4) << BSON("sourceField" << 5)))
            .firstElement(),
        getExpCtx());

    auto firstAstNode = new sdk::ExtensionAggStageAstNodeAdapter(
        sdk::shared_test_stages::AddFruitsToDocumentsAstNode::make());
    auto firstAstHandle = AggStageAstNodeHandle(firstAstNode, kTestCapability);

    auto secondAstNode = new sdk::ExtensionAggStageAstNodeAdapter(
        sdk::shared_test_stages::AddFruitsToDocumentsAstNode::make());
    auto secondAstHandle = AggStageAstNodeHandle(secondAstNode, kTestCapability);

    auto firstOptimizable =
        host::DocumentSourceExtensionOptimizable::create(getExpCtx(), std::move(firstAstHandle));
    auto secondOptimizable =
        host::DocumentSourceExtensionOptimizable::create(getExpCtx(), std::move(secondAstHandle));

    // Stitch the document sources returned by DocumentSourceDocuments::createFromBson(...) before
    // stitching it with the extension stage.
    std::vector<boost::intrusive_ptr<exec::agg::Stage>> stages;
    for (auto& docSource : docSourcesList) {
        stages.push_back(exec::agg::buildStage(docSource));
    }

    // The document sources are stitched in this order: queue -> project -> unwind ->replaceRoot.
    for (size_t i = 1; i < stages.size(); ++i) {
        exec::agg::MockStage::setSource_forTest(stages[i], stages[i - 1].get());
    }

    // Tests that exec::agg::ExtensionStage::setSource() correctly overrides
    // exec::agg::Stage::setSource() and sets the source stage for the transform extension stage.
    auto firstTransformExtensionStage =
        exec::agg::buildStageAndStitch(firstOptimizable, stages.back().get());

    // Set the source of the second transform extension stage to be the first transform extension
    // stage.
    auto secondTransformExtensionStage =
        exec::agg::buildStageAndStitch(secondOptimizable, firstTransformExtensionStage);

    // See sdk::shared_test_stages::TransformExecAggStage for the full expected test documentsuite.
    std::vector<BSONObj> expectedTransforms = {
        BSON("_id" << 1 << "apples" << "red"),
        BSON("_id" << 2 << "oranges" << 5),
        BSON("_id" << 3 << "bananas" << false),
        BSON("_id" << 4 << "tropical fruits" << BSON_ARRAY("rambutan" << "durian" << "lychee")),
        BSON("_id" << 5 << "pie" << 3.14159)};

    // Verify all documents are transformed correctly.
    for (int i = 1; i <= 5; ++i) {
        auto nextResult = secondTransformExtensionStage->getNext();
        ASSERT_TRUE(nextResult.isAdvanced());
        BSONObj docToBson = nextResult.releaseDocument().toBson();

        // Verify transformation added the expected fields.
        ASSERT_TRUE(docToBson.hasField("existingDoc"));
        ASSERT_TRUE(docToBson.hasField("addedFields"));

        // For $documents -> $transformExtensionStage:
        // Verify the source document was preserved in "existingDoc".
        ASSERT_BSONOBJ_EQ(docToBson.getObjectField("existingDoc").getObjectField("existingDoc"),
                          BSON("sourceField" << i));
        // Verify the transformed fields match the expected values.
        ASSERT_BSONOBJ_EQ(docToBson.getObjectField("existingDoc").getObjectField("addedFields"),
                          expectedTransforms[i - 1]);

        // For $transformExtensionStage -> $transformExtensionStage:
        // Verify the source document was preserved in "existingDoc".
        ASSERT_BSONOBJ_EQ(docToBson.getObjectField("existingDoc"),
                          BSON("existingDoc" << BSON("sourceField" << i) << "addedFields"
                                             << expectedTransforms[i - 1]));
        // Verify the transformed fields match the expected values.
        ASSERT_BSONOBJ_EQ(docToBson.getObjectField("addedFields"), expectedTransforms[i - 1]);
    }
    // Verify that the next result after all the documents have been exhausted has a status of EOF.
    ASSERT_TRUE(secondTransformExtensionStage->getNext().isEOF());
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       ShouldPropagateValidGetNextResultsForTransformExtensionStageWithSourceExtensionStage) {
    auto sourceAstNode = new sdk::ExtensionAggStageAstNodeAdapter(
        sdk::shared_test_stages::FruitsAsDocumentsAstNode::make());
    auto sourceAstHandle = AggStageAstNodeHandle(sourceAstNode, kTestCapability);

    auto sourceOptimizable =
        host::DocumentSourceExtensionOptimizable::create(getExpCtx(), std::move(sourceAstHandle));

    auto sourceStage = exec::agg::buildStage(sourceOptimizable);

    auto transformAstNode = new sdk::ExtensionAggStageAstNodeAdapter(
        sdk::shared_test_stages::AddFruitsToDocumentsAstNode::make());
    auto transformAstHandle = AggStageAstNodeHandle(transformAstNode, kTestCapability);

    auto transformOptimizable = host::DocumentSourceExtensionOptimizable::create(
        getExpCtx(), std::move(transformAstHandle));

    // Tests that exec::agg::ExtensionStage::setSource() correctly overrides
    // exec::agg::Stage::setSource() and sets the source stage for the transform extension stage.
    auto extensionStage = exec::agg::buildStageAndStitch(transformOptimizable, sourceStage);

    // See sdk::shared_test_stages::TransformExecAggStage for the full expected test document suite.
    std::vector<BSONObj> expectedTransforms = {
        BSON("_id" << 1 << "apples" << "red"),
        BSON("_id" << 2 << "oranges" << 5),
        BSON("_id" << 3 << "bananas" << false),
        BSON("_id" << 4 << "tropical fruits" << BSON_ARRAY("rambutan" << "durian" << "lychee")),
        BSON("_id" << 5 << "pie" << 3.14159)};

    // Verify all documents are transformed correctly.
    for (int i = 1; i <= 5; ++i) {
        auto next = extensionStage->getNext();
        ASSERT_TRUE(next.isAdvanced());
        BSONObj docToBson = next.releaseDocument().toBson();

        // Verify transformation added the expected fields.
        ASSERT_TRUE(docToBson.hasField("existingDoc"));
        ASSERT_TRUE(docToBson.hasField("addedFields"));

        // Verify the source document was preserved in "existingDoc".
        ASSERT_BSONOBJ_EQ(docToBson.getObjectField("existingDoc"), expectedTransforms[i - 1]);

        // Verify the transformed fields match the expected values.
        ASSERT_BSONOBJ_EQ(docToBson.getObjectField("addedFields"), expectedTransforms[i - 1]);
    }

    // Verify that the next result after all the documents have been exhausted has a status of EOF.
    ASSERT_TRUE(extensionStage->getNext().isEOF());
}

TEST_F(DocumentSourceExtensionOptimizableTest, ShouldEofWhenSourceStageEofsEarly) {
    // Create the $documents stage with test data. $documents is a source stage.
    auto docSourcesList = DocumentSourceDocuments::createFromBson(
        BSON("$documents" << BSON_ARRAY(BSON("sourceField" << 1))).firstElement(), getExpCtx());

    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        sdk::shared_test_stages::AddFruitsToDocumentsAstNode::make());
    auto astHandle = AggStageAstNodeHandle(astNode, kTestCapability);

    auto optimizable =
        host::DocumentSourceExtensionOptimizable::create(getExpCtx(), std::move(astHandle));

    // Stitch the document sources returned by DocumentSourceDocuments::createFromBson(...) before
    // stitching it with the extension stage.
    std::vector<boost::intrusive_ptr<exec::agg::Stage>> stages;
    for (auto& docSource : docSourcesList) {
        stages.push_back(exec::agg::buildStage(docSource));
    }

    // The document sources are stitched in this order: queue -> project -> unwind -> replaceRoot.
    for (size_t i = 1; i < stages.size(); ++i) {
        exec::agg::MockStage::setSource_forTest(stages[i], stages[i - 1].get());
    }

    // Tests that exec::agg::ExtensionStage::setSource() correctly overrides
    // exec::agg::Stage::setSource() and sets the source stage for the transform extension stage.
    auto extensionStage = exec::agg::buildStageAndStitch(optimizable, stages.back().get());

    // See sdk::shared_test_stages::TransformExecAggStage for the full expected test document suite.
    std::vector<BSONObj> expectedTransforms = {BSON("_id" << 1 << "apples" << "red")};

    // Verify all documents are transformed correctly.
    auto next = extensionStage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    BSONObj docToBson = next.releaseDocument().toBson();

    // Verify transformation added the expected fields.
    ASSERT_TRUE(docToBson.hasField("existingDoc"));
    ASSERT_TRUE(docToBson.hasField("addedFields"));

    // Verify the source document was preserved in "existingDoc".
    ASSERT_BSONOBJ_EQ(docToBson.getObjectField("existingDoc"), BSON("sourceField" << 1));

    // Verify the transformed fields match the expected values.
    ASSERT_BSONOBJ_EQ(docToBson.getObjectField("addedFields"), expectedTransforms[0]);

    // Exhausted all documents in stream, should return a status of EOF.
    ASSERT_TRUE(extensionStage->getNext().isEOF());

    // Verify that the status is still EOF even when getNext() is called again.
    ASSERT_TRUE(extensionStage->getNext().isEOF());
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       ShouldPropagateValidGetNextResultsForHostStageTransformStageHostStage) {
    // Create the $documents stage with test data. $documents is a source stage.
    auto docSourcesList = DocumentSourceDocuments::createFromBson(
        BSON("$documents" << BSON_ARRAY(BSON("fruit" << 1)
                                        << BSON("vegetable" << 1) << BSON("fruit" << 1)
                                        << BSON("fruit" << 1) << BSON("vegetable" << 1)))
            .firstElement(),
        getExpCtx());

    auto firstAstNode = new sdk::ExtensionAggStageAstNodeAdapter(
        sdk::shared_test_stages::AddFruitsToDocumentsAstNode::make());
    auto firstAstHandle = AggStageAstNodeHandle(firstAstNode, kTestCapability);

    auto firstOptimizable =
        host::DocumentSourceExtensionOptimizable::create(getExpCtx(), std::move(firstAstHandle));

    boost::intrusive_ptr<DocumentSourceMatch> matchDocSourceStage = DocumentSourceMatch::create(
        BSON("existingDoc" << BSON("fruit" << 1)), make_intrusive<ExpressionContextForTest>());

    // Stitch the document sources returned by DocumentSourceDocuments::createFromBson(...) before
    // stitching it with the extension stage.
    std::vector<boost::intrusive_ptr<exec::agg::Stage>> stages;
    for (auto& docSource : docSourcesList) {
        stages.push_back(exec::agg::buildStage(docSource));
    }

    // The document sources are stitched in this order: queue -> project -> unwind ->replaceRoot.
    for (size_t i = 1; i < stages.size(); ++i) {
        exec::agg::MockStage::setSource_forTest(stages[i], stages[i - 1].get());
    }

    // Tests that exec::agg::ExtensionStage::setSource() correctly overrides
    // exec::agg::Stage::setSource() and sets the source stage for the transform extension stage.
    auto transformExtensionStage =
        exec::agg::buildStageAndStitch(firstOptimizable, stages.back().get());

    // Set the source of the host match stage to be the transform extension stage.
    auto secondTransformStage =
        exec::agg::buildStageAndStitch(matchDocSourceStage, transformExtensionStage);

    // See sdk::shared_test_stages::TransformExecAggStage for the full expected test documentsuite.
    std::vector<BSONObj> expectedTransforms = {
        BSON("_id" << 1 << "apples" << "red"),
        BSON("_id" << 3 << "bananas" << false),
        BSON("_id" << 4 << "tropical fruits" << BSON_ARRAY("rambutan" << "durian" << "lychee"))};

    // Verify all documents are transformed correctly.
    for (int i = 1; i <= 3; ++i) {
        auto nextResult = secondTransformStage->getNext();
        ASSERT_TRUE(nextResult.isAdvanced());
        BSONObj docToBson = nextResult.releaseDocument().toBson();

        // Verify transformation added the expected fields.
        ASSERT_TRUE(docToBson.hasField("existingDoc"));
        ASSERT_TRUE(docToBson.hasField("addedFields"));

        // Verify the source document was preserved in "existingDoc".
        ASSERT_BSONOBJ_EQ(docToBson.getObjectField("existingDoc"), BSON("fruit" << 1));

        // Verify the transformed fields match the expected values.
        ASSERT_BSONOBJ_EQ(docToBson.getObjectField("addedFields"), expectedTransforms[i - 1]);
    }
    // Verify that the next result after all the documents have been exhausted has a status of EOF.
    ASSERT_TRUE(secondTransformStage->getNext().isEOF());
}

TEST_F(DocumentSourceExtensionOptimizableTest, ShouldPropagateSourceMetadata) {
    auto sourceAstNode = new sdk::ExtensionAggStageAstNodeAdapter(
        sdk::shared_test_stages::FruitsAsDocumentsAstNode::make());
    auto sourceAstHandle = AggStageAstNodeHandle(sourceAstNode, kTestCapability);

    auto sourceOptimizable =
        host::DocumentSourceExtensionOptimizable::create(getExpCtx(), std::move(sourceAstHandle));
    auto sourceStage = exec::agg::buildStage(sourceOptimizable);

    const auto& inputResults =
        sdk::shared_test_stages::FruitsAsDocumentsExecStage::getInputResults();
    std::vector<Document> expectedDocuments;
    for (const auto& inputResult : inputResults) {
        expectedDocuments.emplace_back(
            Document::createDocumentWithMetadata(inputResult.first, inputResult.second));
    }

    // Verify metadata is present on output documents.
    for (const auto& expectedDocument : expectedDocuments) {
        auto nextResult = sourceStage->getNext();
        ASSERT_TRUE(nextResult.isAdvanced());

        auto actualDoc = nextResult.releaseDocument();
        const auto& actualMetadata = actualDoc.metadata();
        const auto& expectedMetadata = expectedDocument.metadata();

        // Verify documents match.
        ASSERT_DOCUMENT_EQ(actualDoc, expectedDocument);
        // Verify metadata match.
        ASSERT_EQ(actualMetadata, expectedMetadata);
    }
    ASSERT_TRUE(sourceStage->getNext().isEOF());
}

TEST_F(DocumentSourceExtensionOptimizableTest, TransformReceivesSourceMetadata) {
    auto sourceAstNode = new sdk::ExtensionAggStageAstNodeAdapter(
        sdk::shared_test_stages::FruitsAsDocumentsAstNode::make());
    auto sourceAstHandle = AggStageAstNodeHandle(sourceAstNode, kTestCapability);

    auto sourceOptimizable =
        host::DocumentSourceExtensionOptimizable::create(getExpCtx(), std::move(sourceAstHandle));
    auto sourceStage = exec::agg::buildStage(sourceOptimizable);

    auto transformAstNode = new sdk::ExtensionAggStageAstNodeAdapter(
        sdk::shared_test_stages::AddFruitsToDocumentsAstNode::make());
    auto transformAstHandle = AggStageAstNodeHandle(transformAstNode, kTestCapability);

    auto transformOptimizable = host::DocumentSourceExtensionOptimizable::create(
        getExpCtx(), std::move(transformAstHandle));

    auto transformStage = exec::agg::buildStageAndStitch(transformOptimizable, sourceStage);

    const auto& inputResults =
        sdk::shared_test_stages::FruitsAsDocumentsExecStage::getInputResults();
    std::vector<Document> expectedDocuments;
    for (const auto& inputResult : inputResults) {
        const BSONObj& transformedDocBson =
            BSON("existingDoc" << inputResult.first << "addedFields" << inputResult.first);
        expectedDocuments.emplace_back(
            Document::createDocumentWithMetadata(transformedDocBson, inputResult.second));
    }

    // Verify transform stage output has metadata.
    for (const auto& expectedDocument : expectedDocuments) {
        auto nextResult = transformStage->getNext();
        ASSERT_TRUE(nextResult.isAdvanced());

        auto actualDoc = nextResult.releaseDocument();
        const auto& actualMetadata = actualDoc.metadata();
        const auto& expectedMetadata = expectedDocument.metadata();

        // Verify documents match.
        ASSERT_DOCUMENT_EQ(actualDoc, expectedDocument);
        // Verify metadata match.
        ASSERT_EQ(actualMetadata, expectedMetadata);
    }
    ASSERT_TRUE(transformStage->getNext().isEOF());
}

TEST_F(DocumentSourceExtensionOptimizableTest, ShouldPropagateSortKeyMetadata) {
    auto sourceAstNode =
        new sdk::ExtensionAggStageAstNodeAdapter(ValidateSortKeyMetadataAstStage::make());
    auto sourceAstHandle = AggStageAstNodeHandle(sourceAstNode, kTestCapability);

    auto sourceOptimizable =
        host::DocumentSourceExtensionOptimizable::create(getExpCtx(), std::move(sourceAstHandle));
    auto sourceStage = exec::agg::buildStage(sourceOptimizable);
    const auto& inputResults = ValidateSortKeyMetadataExecStage::getInputResults();

    // Verify $sortKey is present on first three documents.
    for (auto index = 0; index < 3; ++index) {
        auto next = sourceStage->getNext();
        ASSERT_TRUE(next.isAdvanced());
        const auto& actualDocument = next.releaseDocument();
        const auto& expectedDocument = Document::createDocumentWithMetadata(
            inputResults[index].first, inputResults[index].second);
        ASSERT_DOCUMENT_EQ(actualDocument, expectedDocument);
        ASSERT_EQ(actualDocument.metadata(), expectedDocument.metadata());
    }
    // Verify that an error is thrown if the sort key value is empty.
    {
        ASSERT_THROWS_CODE(sourceStage->getNext(), DBException, 31282);
    }
    // Verify an error is thrown when the sort key has an invalid type (neither an object nor an
    // array).
    {
        ASSERT_THROWS_CODE(sourceStage->getNext(), DBException, 11503701);
    }
    ASSERT_TRUE(sourceStage->getNext().isEOF());
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       LiteParsedExpandableClonePreservesStageNameAndNamespace) {
    auto rootParseNode = new sdk::ExtensionAggStageParseNodeAdapter(
        std::make_unique<sdk::shared_test_stages::ExpandToExtAstParseNode>());
    AggStageParseNodeHandle rootHandle{rootParseNode, kTestCapability};
    BSONObj stageBson = createDummySpecFromStageName(sdk::shared_test_stages::kExpandToExtAstName);
    host::DocumentSourceExtensionOptimizable::LiteParsedExpandable original(
        stageBson.firstElement(), std::move(rootHandle), _nss, LiteParserOptions{});

    auto cloned = original.clone();

    // Verify the cloned object has the same stage name.
    ASSERT_EQ(cloned->getParseTimeName(), original.getParseTimeName());
    ASSERT_EQ(cloned->getParseTimeName(),
              std::string(sdk::shared_test_stages::kExpandToExtAstName));
}

TEST_F(DocumentSourceExtensionOptimizableTest, LiteParsedExpandableClonePreservesExpandedPipeline) {
    auto rootParseNode = new sdk::ExtensionAggStageParseNodeAdapter(
        std::make_unique<sdk::shared_test_stages::ExpandToMixedParseNode>());
    AggStageParseNodeHandle rootHandle{rootParseNode, kTestCapability};
    BSONObj stageBson = createDummySpecFromStageName(sdk::shared_test_stages::kExpandToMixedName);
    host::DocumentSourceExtensionOptimizable::LiteParsedExpandable original(
        stageBson.firstElement(), std::move(rootHandle), _nss, LiteParserOptions{});

    auto clonedBase = original.clone();

    // Cast to LiteParsedExpandable to access getExpandedPipeline().
    auto* cloned = dynamic_cast<host::DocumentSourceExtensionOptimizable::LiteParsedExpandable*>(
        clonedBase.get());
    ASSERT_TRUE(cloned != nullptr);

    // Verify the expanded pipelines have the same size.
    const auto& originalExpanded = original.getExpandedPipeline();
    const auto& clonedExpanded = cloned->getExpandedPipeline();
    ASSERT_EQ(originalExpanded.size(), clonedExpanded.size());
    ASSERT_EQ(clonedExpanded.size(), 4);

    // Verify the expanded pipeline elements have matching stage names.
    for (size_t i = 0; i < originalExpanded.size(); ++i) {
        ASSERT_EQ(originalExpanded[i]->getParseTimeName(), clonedExpanded[i]->getParseTimeName());
    }
}

TEST_F(DocumentSourceExtensionOptimizableTest, LiteParsedExpandableClonePreservesProperties) {
    // Use a parse node that expands to a stage with specific properties.
    auto parseNode = new sdk::ExtensionAggStageParseNodeAdapter(
        std::make_unique<ExpandToSearchAggStageParseNode>());
    auto handle = AggStageParseNodeHandle{parseNode, kTestCapability};
    BSONObj stageBson = createDummySpecFromStageName(kExpandToSearchName);

    host::DocumentSourceExtensionOptimizable::LiteParsedExpandable original(
        stageBson.firstElement(), std::move(handle), _nss, LiteParserOptions{});

    auto clonedBase = original.clone();
    auto* cloned = dynamic_cast<host::DocumentSourceExtensionOptimizable::LiteParsedExpandable*>(
        clonedBase.get());
    ASSERT_TRUE(cloned != nullptr);

    // Verify isInitialSource() is preserved.
    ASSERT_EQ(original.isInitialSource(), cloned->isInitialSource());
    ASSERT_TRUE(cloned->isInitialSource());

    // Verify requiresAuthzChecks() is preserved.
    ASSERT_EQ(original.requiresAuthzChecks(), cloned->requiresAuthzChecks());
    ASSERT_TRUE(cloned->requiresAuthzChecks());

    // Verify requiredPrivileges() is preserved.
    auto originalPrivileges =
        original.requiredPrivileges(/*isMongos=*/false, /*bypassDocumentValidation=*/false);
    auto clonedPrivileges =
        cloned->requiredPrivileges(/*isMongos=*/false, /*bypassDocumentValidation=*/false);
    ASSERT_EQ(originalPrivileges.size(), clonedPrivileges.size());
    ASSERT_EQ(clonedPrivileges.size(), 1);
}

TEST_F(DocumentSourceExtensionOptimizableTest, LiteParsedExpandableCloneIsIndependent) {
    // Reset expand counter to verify clone triggers a fresh expansion.
    sdk::shared_test_stages::ExpandToExtParseParseNode::expandCalls = 0;

    auto rootParseNode = new sdk::ExtensionAggStageParseNodeAdapter(
        std::make_unique<sdk::shared_test_stages::ExpandToExtParseParseNode>());
    AggStageParseNodeHandle rootHandle{rootParseNode, kTestCapability};
    BSONObj stageBson =
        createDummySpecFromStageName(sdk::shared_test_stages::kExpandToExtParseName);
    host::DocumentSourceExtensionOptimizable::LiteParsedExpandable original(
        stageBson.firstElement(), std::move(rootHandle), _nss, LiteParserOptions{});

    // Original construction triggered one expand call.
    ASSERT_EQ(sdk::shared_test_stages::ExpandToExtParseParseNode::expandCalls, 1);

    // Clone should trigger another expand call since it's a fresh construction.
    auto cloned = original.clone();
    ASSERT_EQ(sdk::shared_test_stages::ExpandToExtParseParseNode::expandCalls, 2);

    // Verify both have valid expanded pipelines.
    auto* clonedExpandable =
        dynamic_cast<host::DocumentSourceExtensionOptimizable::LiteParsedExpandable*>(cloned.get());
    ASSERT_TRUE(clonedExpandable != nullptr);
    ASSERT_EQ(original.getExpandedPipeline().size(), 1);
    ASSERT_EQ(clonedExpandable->getExpandedPipeline().size(), 1);
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       LiteParsedExpandedClonePreservesStageNameAndNamespace) {
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        sdk::shared_test_stages::TransformAggStageAstNode::make());
    auto handle = AggStageAstNodeHandle{astNode, kTestCapability};

    host::DocumentSourceExtensionOptimizable::LiteParsedExpanded original(
        std::string(sdk::shared_test_stages::kTransformName), std::move(handle), _nss);

    auto cloned = original.clone();

    // Verify the cloned object has the same stage name.
    ASSERT_EQ(cloned->getParseTimeName(), original.getParseTimeName());
    ASSERT_EQ(cloned->getParseTimeName(), std::string(sdk::shared_test_stages::kTransformName));
}

TEST_F(DocumentSourceExtensionOptimizableTest, LiteParsedExpandedClonePreservesIsInitialSource) {
    // Test with a transform stage (not an initial source).
    {
        auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
            sdk::shared_test_stages::TransformAggStageAstNode::make());
        auto handle = AggStageAstNodeHandle{astNode, kTestCapability};

        host::DocumentSourceExtensionOptimizable::LiteParsedExpanded original(
            std::string(sdk::shared_test_stages::kTransformName), std::move(handle), _nss);

        auto cloned = original.clone();

        ASSERT_EQ(original.isInitialSource(), cloned->isInitialSource());
        ASSERT_FALSE(cloned->isInitialSource());
    }

    // Test with a source stage (is an initial source).
    {
        auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
            sdk::shared_test_stages::SearchLikeSourceAggStageAstNode::make());
        auto handle = AggStageAstNodeHandle{astNode, kTestCapability};

        host::DocumentSourceExtensionOptimizable::LiteParsedExpanded original(
            std::string(sdk::shared_test_stages::kSearchLikeSourceStageName),
            std::move(handle),
            _nss);

        auto cloned = original.clone();

        ASSERT_EQ(original.isInitialSource(), cloned->isInitialSource());
        ASSERT_TRUE(cloned->isInitialSource());
    }
}

TEST_F(DocumentSourceExtensionOptimizableTest, LiteParsedExpandedClonePreservesRequiredPrivileges) {
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        SingleActionRequiredPrivilegesAggStageAstNode::make());
    auto handle = AggStageAstNodeHandle{astNode, kTestCapability};

    host::DocumentSourceExtensionOptimizable::LiteParsedExpanded original(
        std::string(SingleActionRequiredPrivilegesAggStageAstNode::kName), std::move(handle), _nss);

    auto cloned = original.clone();

    // Verify requiresAuthzChecks() is preserved.
    ASSERT_EQ(original.requiresAuthzChecks(), cloned->requiresAuthzChecks());
    ASSERT_TRUE(cloned->requiresAuthzChecks());

    // Verify requiredPrivileges() is preserved.
    auto originalPrivileges =
        original.requiredPrivileges(/*isMongos=*/false, /*bypassDocumentValidation=*/false);
    auto clonedPrivileges =
        cloned->requiredPrivileges(/*isMongos=*/false, /*bypassDocumentValidation=*/false);
    ASSERT_EQ(originalPrivileges.size(), clonedPrivileges.size());
    ASSERT_EQ(clonedPrivileges.size(), 1);

    const auto& clonedPrivilege = clonedPrivileges.front();
    ASSERT_TRUE(clonedPrivilege.getResourcePattern().isExactNamespacePattern());
    ASSERT_EQ(clonedPrivilege.getResourcePattern().ns(), _nss);

    const auto& actions = clonedPrivilege.getActions();
    ASSERT_EQ(actions.getActionsAsStringDatas().size(), 1);
    ASSERT_TRUE(actions.contains(ActionType::find));
}

TEST_F(DocumentSourceExtensionOptimizableTest, LiteParsedExpandedCloneWithMultiplePrivileges) {
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        MultipleActionsRequiredPrivilegesAggStageAstNode::make());
    auto handle = AggStageAstNodeHandle{astNode, kTestCapability};

    host::DocumentSourceExtensionOptimizable::LiteParsedExpanded original(
        std::string(MultipleActionsRequiredPrivilegesAggStageAstNode::kName),
        std::move(handle),
        _nss);

    auto cloned = original.clone();

    auto originalPrivileges =
        original.requiredPrivileges(/*isMongos=*/false, /*bypassDocumentValidation=*/false);
    auto clonedPrivileges =
        cloned->requiredPrivileges(/*isMongos=*/false, /*bypassDocumentValidation=*/false);

    ASSERT_EQ(originalPrivileges.size(), clonedPrivileges.size());
    ASSERT_EQ(clonedPrivileges.size(), 1);

    const auto& clonedPrivilege = clonedPrivileges.front();
    const auto& actions = clonedPrivilege.getActions();
    ASSERT_EQ(actions.getActionsAsStringDatas().size(), 2);
    ASSERT_TRUE(actions.contains(ActionType::listIndexes));
    ASSERT_TRUE(actions.contains(ActionType::planCacheRead));
}

TEST_F(DocumentSourceExtensionOptimizableTest, LiteParsedExpandedCloneWithNoPrivileges) {
    auto astNode =
        new sdk::ExtensionAggStageAstNodeAdapter(EmptyRequiredPrivilegesAggStageAstNode::make());
    auto handle = AggStageAstNodeHandle{astNode, kTestCapability};

    host::DocumentSourceExtensionOptimizable::LiteParsedExpanded original(
        std::string(EmptyRequiredPrivilegesAggStageAstNode::kName), std::move(handle), _nss);

    auto cloned = original.clone();

    // Verify requiresAuthzChecks() is preserved (should be false for empty privileges).
    ASSERT_EQ(original.requiresAuthzChecks(), cloned->requiresAuthzChecks());
    ASSERT_FALSE(cloned->requiresAuthzChecks());

    auto clonedPrivileges =
        cloned->requiredPrivileges(/*isMongos=*/false, /*bypassDocumentValidation=*/false);
    ASSERT_EQ(clonedPrivileges, PrivilegeVector{});
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       LiteParsedExpandedCloneProducesIndependentStageParams) {
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        sdk::shared_test_stages::TransformAggStageAstNode::make());
    auto handle = AggStageAstNodeHandle{astNode, kTestCapability};

    host::DocumentSourceExtensionOptimizable::LiteParsedExpanded original(
        std::string(sdk::shared_test_stages::kTransformName), std::move(handle), _nss);

    auto cloned = original.clone();

    // Both original and cloned should be able to produce independent stage params.
    auto originalParams = original.getStageParams();
    auto clonedParams = cloned->getStageParams();

    ASSERT_TRUE(originalParams != nullptr);
    ASSERT_TRUE(clonedParams != nullptr);
    // Params should be different instances.
    ASSERT_NE(originalParams.get(), clonedParams.get());
}

// =============================================================================
// Tests for DocumentSourceExtensionOptimizable construction and properties
// =============================================================================

TEST_F(DocumentSourceExtensionOptimizableTest, TransformConstructionSucceeds) {
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        sdk::shared_test_stages::TransformAggStageAstNode::make());
    auto astHandle = AggStageAstNodeHandle(astNode, kTestCapability);

    DepsTracker deps(QueryMetadataBitSet{});
    auto optimizable =
        host::DocumentSourceExtensionOptimizable::create(getExpCtx(), std::move(astHandle));

    ASSERT_EQ(std::string(optimizable->getSourceName()),
              sdk::shared_test_stages::TransformAggStageDescriptor::kStageName);
    ASSERT_DOES_NOT_THROW(optimizable->getDependencies(&deps));
}

TEST_F(DocumentSourceExtensionOptimizableTest, StageCanSerializeForQueryExecution) {
    using sdk::shared_test_stages::TransformAggStageAstNode;
    using sdk::shared_test_stages::TransformAggStageDescriptor;

    auto arguments = BSON("serializedForExecution" << true);
    auto astNode =
        new sdk::ExtensionAggStageAstNodeAdapter(std::make_unique<TransformAggStageAstNode>(
            TransformAggStageDescriptor::kStageName, arguments));
    auto astHandle = AggStageAstNodeHandle(astNode, kTestCapability);

    auto optimizable =
        host::DocumentSourceExtensionOptimizable::create(getExpCtx(), std::move(astHandle));

    // Test that an extension can provide its own implementation of serialize, that might change
    // the raw spec provided.
    ASSERT_BSONOBJ_EQ(
        optimizable->serialize(query_shape::SerializationOptions()).getDocument().toBson(),
        BSON(TransformAggStageDescriptor::kStageName << arguments));
}

DEATH_TEST_F(DocumentSourceExtensionOptimizableTestDeathTest,
             CreateFromParseNodeHandleWithMultipleNodesFails,
             "519") {
    // Create a parse node that expands to multiple nodes.
    auto parseNode = new sdk::ExtensionAggStageParseNodeAdapter(
        std::make_unique<sdk::shared_test_stages::MidAParseNode>());
    AggStageParseNodeHandle parseNodeHandle{parseNode, kTestCapability};

    [[maybe_unused]] auto optimizable =
        host::DocumentSourceExtensionOptimizable::create(getExpCtx(), std::move(parseNodeHandle));
}

DEATH_TEST_F(DocumentSourceExtensionOptimizableTestDeathTest,
             CreateFromParseNodeHandleWithHostParseNodeFails,
             "519") {
    // Create a parse node that expands to a host parse node.
    auto parseNode = new sdk::ExtensionAggStageParseNodeAdapter(
        std::make_unique<sdk::shared_test_stages::ExpandToHostParseParseNode>());
    auto parseNodeHandle = AggStageParseNodeHandle(parseNode, kTestCapability);

    [[maybe_unused]] auto optimizable =
        host::DocumentSourceExtensionOptimizable::create(getExpCtx(), std::move(parseNodeHandle));
}

DEATH_TEST_F(DocumentSourceExtensionOptimizableTestDeathTest,
             CreateFromParseNodeHandleWithExtensionParseNodeFails,
             "519") {
    // Create a parse node that expands to an extension parse node handle.
    auto parseNode = new sdk::ExtensionAggStageParseNodeAdapter(
        std::make_unique<sdk::shared_test_stages::ExpandToExtParseParseNode>());
    auto parseNodeHandle = AggStageParseNodeHandle(parseNode, kTestCapability);

    [[maybe_unused]] auto optimizable =
        host::DocumentSourceExtensionOptimizable::create(getExpCtx(), std::move(parseNodeHandle));
}

TEST_F(DocumentSourceExtensionOptimizableTest, StageWithDefaultStaticProperties) {
    // These should also be the default static properties for Transform stages.
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        sdk::shared_test_stages::TransformAggStageAstNode::make());
    auto astHandle = AggStageAstNodeHandle(astNode, kTestCapability);

    auto optimizable =
        host::DocumentSourceExtensionOptimizable::create(getExpCtx(), std::move(astHandle));

    const auto& staticProperties = optimizable->getStaticProperties();
    ASSERT_TRUE(staticProperties.getRequiresInputDocSource());
    ASSERT_EQ(staticProperties.getPosition(), MongoExtensionPositionRequirementEnum::kNone);
    ASSERT_EQ(staticProperties.getHostType(), MongoExtensionHostTypeRequirementEnum::kNone);
    ASSERT_EQ(staticProperties.getStreamType(), MongoExtensionStreamTypeEnum::kStreaming);
    ASSERT_TRUE(staticProperties.getPreservesUpstreamMetadata());
    ASSERT_FALSE(staticProperties.getRequiredMetadataFields().has_value());
    ASSERT_FALSE(staticProperties.getProvidedMetadataFields().has_value());
    ASSERT_TRUE(staticProperties.getAllowedInUnionWith());
    // MongoExtensionStaticProperties has allowedInLookup/allowedInFacet as 'default: true' in the
    // IDL. The host controls actual lookup/facet allowance: lookup is gated by
    // featureFlagExtensionsInsideHybridSearch (now default-on), facet remains disabled pending
    // SERVER-117260.
    ASSERT_TRUE(staticProperties.getAllowedInLookup());
    ASSERT_TRUE(staticProperties.getAllowedInFacet());

    auto constraints = optimizable->constraints(PipelineSplitState::kUnsplit);

    ASSERT_EQ(constraints.streamType, StageConstraints::StreamType::kStreaming);
    ASSERT_EQ(constraints.requiredPosition, StageConstraints::PositionRequirement::kNone);
    ASSERT_EQ(constraints.hostRequirement, StageConstraints::HostTypeRequirement::kNone);
    ASSERT_TRUE(constraints.requiresInputDocSource);
    ASSERT_TRUE(constraints.consumesLogicalCollectionData);
    ASSERT_EQ(constraints.unionRequirement, StageConstraints::UnionRequirement::kAllowed);
    ASSERT_EQ(constraints.lookupRequirement, StageConstraints::LookupRequirement::kAllowed);
    ASSERT_EQ(constraints.facetRequirement, StageConstraints::FacetRequirement::kNotAllowed);
}

TEST_F(DocumentSourceExtensionOptimizableTest, SearchLikeStageWithSourceStageStaticProperties) {
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        sdk::shared_test_stages::SearchLikeSourceAggStageAstNode::make());
    auto astHandle = AggStageAstNodeHandle(astNode, kTestCapability);

    auto optimizable =
        host::DocumentSourceExtensionOptimizable::create(getExpCtx(), std::move(astHandle));

    const auto& staticProperties = optimizable->getStaticProperties();
    ASSERT_FALSE(staticProperties.getRequiresInputDocSource());
    ASSERT_EQ(staticProperties.getPosition(), MongoExtensionPositionRequirementEnum::kFirst);
    ASSERT_EQ(staticProperties.getHostType(),
              MongoExtensionHostTypeRequirementEnum::kTargetedShards);
    ASSERT_TRUE(staticProperties.getProvidedMetadataFields().has_value());
    ASSERT_TRUE(staticProperties.getRequiredMetadataFields().has_value());

    auto constraints = optimizable->constraints(PipelineSplitState::kUnsplit);

    ASSERT_EQ(constraints.requiredPosition, StageConstraints::PositionRequirement::kFirst);
    ASSERT_EQ(constraints.hostRequirement, StageConstraints::HostTypeRequirement::kTargetedShards);
    ASSERT_FALSE(constraints.requiresInputDocSource);
    ASSERT_FALSE(constraints.consumesLogicalCollectionData);
}

TEST_F(DocumentSourceExtensionOptimizableTest, SearchLikeStageWithMetadataFields) {
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        sdk::shared_test_stages::SearchLikeSourceAggStageAstNode::make());
    auto astHandle = AggStageAstNodeHandle(astNode, kTestCapability);

    auto optimizable =
        host::DocumentSourceExtensionOptimizable::create(getExpCtx(), std::move(astHandle));

    DepsTracker deps(QueryMetadataBitSet{});
    deps.setMetadataAvailable(DocumentMetadataFields::kScore);

    optimizable->getDependencies(&deps);

    ASSERT_FALSE(deps.getAvailableMetadata()[DocumentMetadataFields::kScore]);
    ASSERT_TRUE(deps.getAvailableMetadata()[DocumentMetadataFields::kSearchHighlights]);
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       SearchLikeStageWithMetadataFieldsWithPreserveUpstreamMetadata) {
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        sdk::shared_test_stages::SearchLikeSourceWithPreserveUpstreamMetadataAstNode::make());
    auto astHandle = AggStageAstNodeHandle(astNode, kTestCapability);

    auto optimizable =
        host::DocumentSourceExtensionOptimizable::create(getExpCtx(), std::move(astHandle));

    DepsTracker deps(QueryMetadataBitSet{});
    deps.setMetadataAvailable(DocumentMetadataFields::kSearchScore);

    optimizable->getDependencies(&deps);

    ASSERT_TRUE(deps.getAvailableMetadata()[DocumentMetadataFields::kScore]);
    ASSERT_TRUE(deps.getAvailableMetadata()[DocumentMetadataFields::kSearchHighlights]);
}

TEST_F(DocumentSourceExtensionOptimizableTest, SearchLikeStageWithNoSourceMetadata) {
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        sdk::shared_test_stages::SearchLikeSourceAggStageAstNode::make());
    auto astHandle = AggStageAstNodeHandle(astNode, kTestCapability);

    auto optimizable =
        host::DocumentSourceExtensionOptimizable::create(getExpCtx(), std::move(astHandle));

    DepsTracker deps(DepsTracker::kNoMetadata);

    ASSERT_THROWS_CODE(optimizable->getDependencies(&deps), AssertionException, 40218);
}

TEST_F(DocumentSourceExtensionOptimizableTest, SearchLikeStageWithNoSuitableSourceMetadata) {
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        sdk::shared_test_stages::SearchLikeSourceAggStageAstNode::make());
    auto astHandle = AggStageAstNodeHandle(astNode, kTestCapability);

    auto optimizable =
        host::DocumentSourceExtensionOptimizable::create(getExpCtx(), std::move(astHandle));

    DepsTracker deps(DepsTracker::kAllGeoNearData);

    ASSERT_THROWS_CODE(optimizable->getDependencies(&deps), AssertionException, 40218);
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       SearchLikeStageWithMetadataFieldsWithInvalidRequiredMetadataField) {
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        sdk::shared_test_stages::SearchLikeSourceWithInvalidRequiredMetadataFieldAstNode::make());
    auto astHandle = AggStageAstNodeHandle(astNode, kTestCapability);

    auto optimizable =
        host::DocumentSourceExtensionOptimizable::create(getExpCtx(), std::move(astHandle));

    DepsTracker deps(QueryMetadataBitSet{});
    deps.setMetadataAvailable(DocumentMetadataFields::kSearchScore);

    ASSERT_THROWS_CODE(optimizable->getDependencies(&deps), AssertionException, 12489100);
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       SearchLikeStageWithMetadataFieldsWithInvalidProvidedMetadataField) {
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        sdk::shared_test_stages::SearchLikeSourceWithInvalidProvidedMetadataFieldAstNode::make());
    auto astHandle = AggStageAstNodeHandle(astNode, kTestCapability);

    auto optimizable =
        host::DocumentSourceExtensionOptimizable::create(getExpCtx(), std::move(astHandle));

    DepsTracker deps(QueryMetadataBitSet{});
    deps.setMetadataAvailable(DocumentMetadataFields::kSearchScore);

    ASSERT_THROWS_CODE(optimizable->getDependencies(&deps), AssertionException, 12489100);
}

TEST_F(DocumentSourceExtensionOptimizableTest, StageWithNonDefaultSubPipelineStaticProperties) {
    auto properties = BSON("streamType" << "blocking" << "allowedInUnionWith" << false
                                        << "allowedInLookup" << false << "allowedInFacet" << false);
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        std::make_unique<sdk::shared_test_stages::CustomPropertiesAstNode>(properties));
    auto astHandle = AggStageAstNodeHandle(astNode, kTestCapability);

    auto optimizable =
        host::DocumentSourceExtensionOptimizable::create(getExpCtx(), std::move(astHandle));

    const auto& staticProperties = optimizable->getStaticProperties();
    ASSERT_FALSE(staticProperties.getAllowedInUnionWith());
    ASSERT_FALSE(staticProperties.getAllowedInLookup());
    ASSERT_FALSE(staticProperties.getAllowedInFacet());

    auto constraints = optimizable->constraints(PipelineSplitState::kUnsplit);
    ASSERT_EQ(constraints.streamType, StageConstraints::StreamType::kBlocking);
    ASSERT_EQ(constraints.unionRequirement, StageConstraints::UnionRequirement::kNotAllowed);
    ASSERT_EQ(constraints.lookupRequirement, StageConstraints::LookupRequirement::kNotAllowed);
    ASSERT_EQ(constraints.facetRequirement, StageConstraints::FacetRequirement::kNotAllowed);
}

TEST_F(DocumentSourceExtensionOptimizableTest, DistributedPlanLogicReturnsNoneWhenNoDPL) {
    // TransformLogicalAggStage returns nullptr for getDistributedPlanLogic(), which should result
    // in boost::none being returned.
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        sdk::shared_test_stages::TransformAggStageAstNode::make());
    auto astHandle = AggStageAstNodeHandle(astNode, kTestCapability);

    auto optimizable =
        host::DocumentSourceExtensionOptimizable::create(getExpCtx(), std::move(astHandle));

    auto dpl = optimizable->distributedPlanLogic(nullptr);
    ASSERT_FALSE(dpl.has_value());
}

namespace {
class InvalidDPLLogicalStageWithMismatch
    : public sdk::shared_test_stages::TransformLogicalAggStage {
public:
    boost::optional<sdk::DistributedPlanLogic> getDistributedPlanLogic() const override {
        sdk::DistributedPlanLogic dpl;

        {
            // Create a merging pipeline with a logical stage that is different from this one.
            std::vector<VariantDPLHandle> elements;
            elements.emplace_back(extension::LogicalAggStageHandle{
                new sdk::ExtensionLogicalAggStageAdapter(
                    sdk::shared_test_stages::MergeOnlyDPLLogicalStage::make()),
                kTestCapability});
            dpl.mergingPipeline = sdk::DPLArrayContainer(std::move(elements));
        }

        return dpl;
    }
};

class InvalidDPLLogicalStageWithHostAllocatedExtension
    : public sdk::shared_test_stages::TransformLogicalAggStage {
public:
    boost::optional<sdk::DistributedPlanLogic> getDistributedPlanLogic() const override {
        sdk::DistributedPlanLogic dpl;

        {
            std::vector<VariantDPLHandle> elements;
            // Using createHostAggStageParseNode with extension stage BSON.
            elements.emplace_back(sdk::HostServicesAPI::getInstance()->createHostAggStageParseNode(
                BSON(std::string(sdk::shared_test_stages::kTransformName) << BSONObj())));
            dpl.mergingPipeline = sdk::DPLArrayContainer(std::move(elements));
        }

        return dpl;
    }
};
}  // namespace

DEATH_TEST_F(DocumentSourceExtensionOptimizableTestDeathTest,
             DistributedPlanLogicReturnsErrorWhenGivenMismatchedLogicalStage,
             "519") {
    auto logicalStage = new sdk::ExtensionLogicalAggStageAdapter(
        std::make_unique<InvalidDPLLogicalStageWithMismatch>());
    auto logicalStageHandle = LogicalAggStageHandle(logicalStage, kTestCapability);

    auto optimizable = host::DocumentSourceExtensionOptimizable::create(
        getExpCtx(), std::move(logicalStageHandle), MongoExtensionStaticProperties{});

    optimizable->distributedPlanLogic(nullptr);
}

DEATH_TEST_F(DocumentSourceExtensionOptimizableTestDeathTest,
             DistributedPlanLogicReturnsErrorWhenGivenDPLWithHostAllocatedExtension,
             "519") {
    // Register "$transformStage" as an extension stage.
    std::unique_ptr<host::HostPortal> hostPortal =
        std::make_unique<host::HostPortal>(kTestCapability);
    host_connector::HostPortalAdapter portal{1, "", std::move(hostPortal)};
    portal.getImpl().registerStageDescriptor(&_transformStaticDescriptor);

    auto logicalStage = new sdk::ExtensionLogicalAggStageAdapter(
        std::make_unique<InvalidDPLLogicalStageWithHostAllocatedExtension>());
    auto logicalStageHandle = LogicalAggStageHandle(logicalStage, kTestCapability);

    auto optimizable = host::DocumentSourceExtensionOptimizable::create(
        getExpCtx(), std::move(logicalStageHandle), MongoExtensionStaticProperties{});

    optimizable->distributedPlanLogic(nullptr);
}

TEST_F(DocumentSourceExtensionOptimizableTest, DistributedPlanLogicWithMergeOnlyStage) {
    // Create a stage that returns DPL with merge-only stages containing all three types of
    // VariantDPLHandle.
    auto logicalStage = new sdk::ExtensionLogicalAggStageAdapter(
        sdk::shared_test_stages::MergeOnlyDPLLogicalStage::make());
    auto logicalStageHandle = LogicalAggStageHandle(logicalStage, kTestCapability);

    // Initialize properties with a non-default value.
    auto properties =
        MongoExtensionStaticProperties::parse(BSON("requiresInputDocSource" << false));

    auto optimizable = host::DocumentSourceExtensionOptimizable::create(
        getExpCtx(), std::move(logicalStageHandle), properties);

    auto dpl = optimizable->distributedPlanLogic(nullptr);
    ASSERT_TRUE(dpl.has_value());

    const auto& logic = dpl.get();

    // Verify shards pipeline is empty (nullptr).
    ASSERT_EQ(logic.shardsStage, nullptr);

    // Verify merging pipeline has three stages, one for each type of VariantDPLHandle.
    ASSERT_EQ(logic.mergingStages.size(), 3U);

    // Verify the first stage is from a host-defined parse node ($match).
    auto firstStageIt = logic.mergingStages.begin();
    ASSERT_NE(*firstStageIt, nullptr);
    ASSERT_EQ(std::string((*firstStageIt)->getSourceName()), "$match");

    // Verify the second stage is from an extension-defined parse node ($transformStage).
    auto secondStageIt = std::next(firstStageIt);
    ASSERT_NE(*secondStageIt, nullptr);
    ASSERT_EQ(std::string((*secondStageIt)->getSourceName()),
              sdk::shared_test_stages::TransformAggStageDescriptor::kStageName);

    // Verify the third stage is from a logical stage handle ($transformStage).
    auto thirdStageIt = std::next(secondStageIt);
    ASSERT_NE(*thirdStageIt, nullptr);
    ASSERT_EQ(std::string((*thirdStageIt)->getSourceName()),
              sdk::shared_test_stages::kMergeOnlyDPLStageName);
    // The new logical stage should inherit the original stage's static properties.
    ASSERT_EQ(static_cast<host::DocumentSourceExtensionOptimizable*>(thirdStageIt->get())
                  ->getStaticProperties()
                  .getRequiresInputDocSource(),
              properties.getRequiresInputDocSource());

    // Verify sort pattern is empty.
    ASSERT_FALSE(logic.mergeSortPattern.has_value());
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       CreateFromParseNodeHandleWithSingleExtensionAstNode) {
    // Create a parse node that expands to a single extension AST node.
    auto parseNode = new sdk::ExtensionAggStageParseNodeAdapter(
        std::make_unique<sdk::shared_test_stages::ExpandToExtAstParseNode>());
    auto parseNodeHandle = AggStageParseNodeHandle(parseNode, kTestCapability);

    auto optimizable =
        host::DocumentSourceExtensionOptimizable::create(getExpCtx(), std::move(parseNodeHandle));

    ASSERT_TRUE(optimizable);
    ASSERT_EQ(std::string(optimizable->getSourceName()),
              sdk::shared_test_stages::TransformAggStageDescriptor::kStageName);
}

namespace {
/**
 * A parse node that expands to multiple stages (3 stages) for testing multi-stage expansion
 * in the DPL merging pipeline.
 */
class MultiExpandMergingParseNode : public sdk::AggStageParseNode {
public:
    static constexpr std::string_view kStageName = "$multiExpandMerging";
    static constexpr size_t kExpansionSize = 3;

    MultiExpandMergingParseNode() : sdk::AggStageParseNode(kStageName) {}

    size_t getExpandedSize() const override {
        return kExpansionSize;
    }

    std::vector<VariantNodeHandle> expand() const override {
        std::vector<VariantNodeHandle> out;
        out.reserve(kExpansionSize);

        // Expands to 3 stages:
        // 1) Extension AST node -> DocumentSourceExtensionOptimizable.
        out.emplace_back(
            AggStageAstNodeHandle{new sdk::ExtensionAggStageAstNodeAdapter(
                                      sdk::shared_test_stages::TransformAggStageAstNode::make()),
                                  kTestCapability});

        // 2) Host $match -> DocumentSourceMatch.
        out.emplace_back(
            AggStageParseNodeHandle{new host::HostAggStageParseNodeAdapter(
                                        sdk::shared_test_stages::TransformHostParseNode::make(
                                            BSON("$match" << BSON("merged" << true))),
                                        kTestCapability),
                                    kTestCapability});

        // 3) Host $limit -> DocumentSourceLimit.
        out.emplace_back(AggStageParseNodeHandle{
            new host::HostAggStageParseNodeAdapter(
                sdk::shared_test_stages::TransformHostParseNode::make(BSON("$limit" << 10)),
                kTestCapability),
            kTestCapability});

        return out;
    }

    BSONObj getQueryShape(const sdk::QueryShapeOptsHandle&) const override {
        return BSON(std::string(kStageName) << BSONObj());
    }

    std::unique_ptr<sdk::AggStageParseNode> clone() const override {
        return std::make_unique<MultiExpandMergingParseNode>();
    }
};

/**
 * A logical stage that returns DPL with a merging pipeline containing a single parse node
 * that expands to multiple DocumentSources.
 */
class MultiExpandDPLLogicalStage : public sdk::shared_test_stages::TransformLogicalAggStage {
public:
    static constexpr std::string_view kStageName = "$multiExpandDPL";

    MultiExpandDPLLogicalStage()
        : sdk::shared_test_stages::TransformLogicalAggStage(kStageName, BSONObj()) {}

    boost::optional<sdk::DistributedPlanLogic> getDistributedPlanLogic() const override {
        sdk::DistributedPlanLogic dpl;

        // Merging pipeline: a single parse node that expands to 3 DocumentSources.
        std::vector<VariantDPLHandle> mergingElements;
        mergingElements.emplace_back(
            AggStageParseNodeHandle{new sdk::ExtensionAggStageParseNodeAdapter(
                                        std::make_unique<MultiExpandMergingParseNode>()),
                                    kTestCapability});
        dpl.mergingPipeline = sdk::DPLArrayContainer(std::move(mergingElements));

        return dpl;
    }

    static std::unique_ptr<sdk::LogicalAggStage> make() {
        return std::make_unique<MultiExpandDPLLogicalStage>();
    }
};
}  // namespace

TEST_F(DocumentSourceExtensionOptimizableTest,
       DistributedPlanLogicExpandsParseNodeToMultipleStages) {
    // Create a stage whose DPL merging pipeline contains a single parse node that expands to 3
    // DocumentSources.
    auto logicalStage =
        new sdk::ExtensionLogicalAggStageAdapter(std::make_unique<MultiExpandDPLLogicalStage>());
    auto logicalStageHandle = LogicalAggStageHandle(logicalStage, kTestCapability);

    auto optimizable = host::DocumentSourceExtensionOptimizable::create(
        getExpCtx(), std::move(logicalStageHandle), MongoExtensionStaticProperties{});

    auto dpl = optimizable->distributedPlanLogic(nullptr);
    ASSERT_TRUE(dpl.has_value());

    const auto& logic = dpl.get();

    // Verify shards pipeline is empty.
    ASSERT_EQ(logic.shardsStage, nullptr);

    // Verify merging pipeline has 3 stages from the single parse node that expanded.
    ASSERT_EQ(logic.mergingStages.size(), 3U);

    auto it = logic.mergingStages.begin();

    // First stage: extension DocumentSourceExtensionOptimizable ($transformStage).
    ASSERT_NE(*it, nullptr);
    ASSERT_EQ(std::string((*it)->getSourceName()),
              sdk::shared_test_stages::TransformAggStageDescriptor::kStageName);

    // Second stage: host $match.
    ++it;
    ASSERT_NE(*it, nullptr);
    ASSERT_EQ(std::string((*it)->getSourceName()), "$match");

    // Third stage: host $limit.
    ++it;
    ASSERT_NE(*it, nullptr);
    ASSERT_EQ(std::string((*it)->getSourceName()), "$limit");
}

namespace {
class ConfigurableViewPolicyTestAstNode : public sdk::AggStageAstNode {
public:
    static inline const std::string kStageName = "$testStage";

    ConfigurableViewPolicyTestAstNode(MongoExtensionFirstStageViewApplicationPolicy viewPolicy,
                                      bool requiresInputDocSource = true)
        : sdk::AggStageAstNode("$configurableViewPolicyAndBindingTest"),
          _viewPolicy(viewPolicy),
          _requiresInputDocSource(requiresInputDocSource) {}

    BSONObj getProperties() const override {
        return BSON("requiresInputDocSource" << _requiresInputDocSource);
    }

    std::unique_ptr<sdk::LogicalAggStage> promote(
        const ::MongoExtensionCatalogContext& catalogContext) const override {
        MONGO_UNIMPLEMENTED;
    }

    std::unique_ptr<sdk::AggStageAstNode> clone() const override {
        MONGO_UNIMPLEMENTED;
    }

    MongoExtensionFirstStageViewApplicationPolicy getFirstStageViewApplicationPolicy()
        const override {
        return _viewPolicy;
    }

    void bindResolvedNamespace(const sdk::ResolvedNamespace& resolvedNamespace) override {
        _boundViewName = std::string(resolvedNamespace.viewName());
    }

    std::string getBoundViewName() const {
        return _boundViewName;
    }

    static inline std::unique_ptr<sdk::AggStageAstNode> make(
        MongoExtensionFirstStageViewApplicationPolicy viewPolicy,
        bool requiresInputDocSource = true) {
        return std::make_unique<ConfigurableViewPolicyTestAstNode>(viewPolicy,
                                                                   requiresInputDocSource);
    }

private:
    MongoExtensionFirstStageViewApplicationPolicy _viewPolicy;
    bool _requiresInputDocSource;
    std::string _boundViewName;
};

void testViewPolicyHelper(const NamespaceString& nss,
                          MongoExtensionFirstStageViewApplicationPolicy extensionPolicy,
                          FirstStageViewApplicationPolicy expectedPolicy,
                          const std::string& expectedViewName) {
    auto astNodeImpl = ConfigurableViewPolicyTestAstNode::make(extensionPolicy);
    auto* astNodeImplPtr = static_cast<ConfigurableViewPolicyTestAstNode*>(astNodeImpl.get());
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(std::move(astNodeImpl));
    auto handle = AggStageAstNodeHandle{astNode, kTestCapability};
    auto ifrContext = std::make_shared<IncrementalFeatureRolloutContext>();

    host::DocumentSourceExtensionOptimizable::LiteParsedExpanded liteParsed(
        ConfigurableViewPolicyTestAstNode::kStageName, std::move(handle), nss, ifrContext);

    const auto viewNss = NamespaceString::createNamespaceString_forTest("test.view"sv);
    const auto resolvedNss = NamespaceString::createNamespaceString_forTest("test.collection"sv);
    std::vector<BSONObj> viewPipeline = {BSON("$match" << BSON("x" << 1))};
    auto view = ResolvedNamespace::makeForView(viewNss, resolvedNss, std::move(viewPipeline));

    ASSERT_EQ(liteParsed.getFirstStageViewApplicationPolicy(), expectedPolicy);
    liteParsed.bindResolvedNamespace(view, {});
    ASSERT_EQ(astNodeImplPtr->getBoundViewName(), expectedViewName);
}

// AstNode that validates view pipeline allows only $match, $addFields, $set (mirrors
// view_pipeline_validator test_example extension).
class ViewPipelineValidatorTestAstNode : public sdk::AggStageAstNode {
public:
    static inline const std::string kStageName = "$validateViewPipeline";

    ViewPipelineValidatorTestAstNode() : sdk::AggStageAstNode(kStageName) {}

    std::unique_ptr<sdk::LogicalAggStage> promote(
        const ::MongoExtensionCatalogContext& catalogContext) const override {
        MONGO_UNIMPLEMENTED;
    }

    std::unique_ptr<sdk::AggStageAstNode> clone() const override {
        return std::make_unique<ViewPipelineValidatorTestAstNode>();
    }

    void bindResolvedNamespace(const sdk::ResolvedNamespace& resolvedNamespace) override {
        for (const auto& stage : resolvedNamespace.viewPipeline()) {
            if (stage.isEmpty()) {
                continue;
            }
            std::string_view stageName = stage.firstElement().fieldNameStringData();
            if (stageName != "$match" && stageName != "$addFields" && stageName != "$set") {
                uasserted(
                    ErrorCodes::BadValue,
                    str::stream()
                        << "View pipeline stage '" << stageName
                        << "' is not allowed. Only $match, $addFields, and $set are permitted.");
            }
        }
    }
};

void runViewPipelineValidatorCallback(const std::vector<BSONObj>& viewPipeline) {
    auto astNodeImpl = std::make_unique<ViewPipelineValidatorTestAstNode>();
    auto handle = AggStageAstNodeHandle{
        new sdk::ExtensionAggStageAstNodeAdapter(std::move(astNodeImpl)), kTestCapability};
    auto ifrContext = std::make_shared<IncrementalFeatureRolloutContext>();

    host::DocumentSourceExtensionOptimizable::LiteParsedExpanded liteParsed(
        ViewPipelineValidatorTestAstNode::kStageName, std::move(handle), nss, ifrContext);

    const auto viewNss = NamespaceString::createNamespaceString_forTest("test.view"sv);
    const auto resolvedNss = NamespaceString::createNamespaceString_forTest("test.coll"sv);
    std::vector<BSONObj> pipelineCopy = viewPipeline;
    auto view = ResolvedNamespace::makeForView(viewNss, resolvedNss, std::move(pipelineCopy));

    liteParsed.bindResolvedNamespace(view, {});
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       LiteParsedExpandedGetViewPolicyWithDefaultPrependAndCallback) {
    unittest::ServerParameterGuard featureFlag{"featureFlagExtensionsInsideHybridSearch", true};

    const auto viewNss = NamespaceString::createNamespaceString_forTest("test.view"sv);
    testViewPolicyHelper(_nss,
                         MongoExtensionFirstStageViewApplicationPolicy::kDefaultPrepend,
                         FirstStageViewApplicationPolicy::kDefaultPrepend,
                         viewNss.coll().data());
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       LiteParsedExpandedGetViewPolicyWithDoNothingAndCallback) {
    unittest::ServerParameterGuard featureFlag{"featureFlagExtensionsInsideHybridSearch", true};

    const auto viewNss = NamespaceString::createNamespaceString_forTest("test.view"sv);
    testViewPolicyHelper(_nss,
                         MongoExtensionFirstStageViewApplicationPolicy::kDoNothing,
                         FirstStageViewApplicationPolicy::kDoNothing,
                         viewNss.coll().data());
}

std::unique_ptr<host::DocumentSourceExtensionOptimizable::LiteParsedExpanded>
makeSourceStageLiteParsedExpanded(MongoExtensionFirstStageViewApplicationPolicy viewPolicy,
                                  const NamespaceString& nss) {
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        ConfigurableViewPolicyTestAstNode::make(viewPolicy, /*requiresInputDocSource=*/false));
    auto handle = AggStageAstNodeHandle{astNode, kTestCapability};
    auto ifrContext = std::make_shared<IncrementalFeatureRolloutContext>();
    return std::make_unique<host::DocumentSourceExtensionOptimizable::LiteParsedExpanded>(
        ConfigurableViewPolicyTestAstNode::kStageName, std::move(handle), nss, ifrContext);
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       LiteParsedExpandedRejectsSourceStageWithDefaultPrependViewPolicy) {
    unittest::ServerParameterGuard featureFlag{"featureFlagExtensionsInsideHybridSearch", true};

    ASSERT_THROWS_CODE(makeSourceStageLiteParsedExpanded(
                           MongoExtensionFirstStageViewApplicationPolicy::kDefaultPrepend, _nss),
                       AssertionException,
                       13844100);
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       LiteParsedExpandedAcceptsSourceStageWithDoNothingViewPolicy) {
    unittest::ServerParameterGuard featureFlag{"featureFlagExtensionsInsideHybridSearch", true};

    auto liteParsed = makeSourceStageLiteParsedExpanded(
        MongoExtensionFirstStageViewApplicationPolicy::kDoNothing, _nss);
    ASSERT_EQ(liteParsed->getFirstStageViewApplicationPolicy(),
              FirstStageViewApplicationPolicy::kDoNothing);
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       LiteParsedExpandedRejectsViewForSourceStageRelyingOnSdkDefault) {
    unittest::ServerParameterGuard featureFlag{"featureFlagExtensionsInsideHybridSearch", true};

    // This stage declares itself a source and does not override bindResolvedNamespace, so it relies
    // on the SDK default, which rejects views.
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        sdk::shared_test_stages::SearchLikeSourceAggStageAstNode::make());
    auto handle = AggStageAstNodeHandle{astNode, kTestCapability};
    auto ifrContext = std::make_shared<IncrementalFeatureRolloutContext>();
    host::DocumentSourceExtensionOptimizable::LiteParsedExpanded liteParsed(
        std::string(sdk::shared_test_stages::kSearchLikeSourceStageName),
        std::move(handle),
        _nss,
        ifrContext);

    const auto viewNss = NamespaceString::createNamespaceString_forTest("test.view"sv);
    const auto resolvedNss = NamespaceString::createNamespaceString_forTest("test.collection"sv);
    std::vector<BSONObj> viewPipeline = {BSON("$match" << BSON("x" << 1))};
    auto view = ResolvedNamespace::makeForView(viewNss, resolvedNss, std::move(viewPipeline));

    ASSERT_THROWS_CODE(liteParsed.bindResolvedNamespace(view, {}), DBException, 13844101);
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       ViewPipelineValidatorAcceptsOnlyMatchAddFieldsSetStages) {
    unittest::ServerParameterGuard featureFlag{"featureFlagExtensionsInsideHybridSearch", true};

    // Valid: $match and $addFields (and $set) are allowed.
    runViewPipelineValidatorCallback({BSON("$match" << BSON("x" << 1))});
    runViewPipelineValidatorCallback({BSON("$addFields" << BSON("y" << 1))});
    runViewPipelineValidatorCallback({BSON("$set" << BSON("z" << 1))});
    runViewPipelineValidatorCallback(
        {BSON("$match" << BSON("x" << 1)), BSON("$addFields" << BSON("y" << 1))});

    // Valid: empty pipeline.
    runViewPipelineValidatorCallback({});
}

TEST_F(DocumentSourceExtensionOptimizableTest, ViewPipelineValidatorRejectsDisallowedStages) {
    unittest::ServerParameterGuard featureFlag{"featureFlagExtensionsInsideHybridSearch", true};

    ASSERT_THROWS(runViewPipelineValidatorCallback({BSON("$project" << BSON("x" << 1))}),
                  AssertionException);

    ASSERT_THROWS(runViewPipelineValidatorCallback({BSON("$match" << BSON("x" << 1)),
                                                    BSON("$lookup" << BSON("from" << "other"
                                                                                  << "localField"
                                                                                  << "id"
                                                                                  << "foreignField"
                                                                                  << "id"
                                                                                  << "as"
                                                                                  << "joined"))}),
                  AssertionException);
}

TEST_F(DocumentSourceExtensionOptimizableTest, ExtensionStageDocsNeededBoundsReturnsUnknown) {
    auto astNode = std::make_unique<sdk::shared_test_stages::TransformAggStageAstNode>();
    AggStageAstNodeHandle handle{new sdk::ExtensionAggStageAstNodeAdapter(std::move(astNode)),
                                 kTestCapability};
    auto extensionStage =
        host::DocumentSourceExtensionOptimizable::create(getExpCtx(), std::move(handle));

    auto pipeline = Pipeline::create({extensionStage}, getExpCtx());
    auto bounds = extractDocsNeededBounds(*pipeline);

    ASSERT_TRUE(std::holds_alternative<docs_needed_bounds::Unknown>(bounds.getMinBounds()));
    ASSERT_TRUE(std::holds_alternative<docs_needed_bounds::Unknown>(bounds.getMaxBounds()));
}

// DocsNeededBounds callback tests for effects.

TEST_F(DocumentSourceExtensionOptimizableTest, ExtensionStageDocsNeededBoundsBlockingAlone) {
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        std::make_unique<sdk::shared_test_stages::CustomBoundsAstNode>(
            BSONObj(), BSON("effect" << "blocking")));
    AggStageAstNodeHandle handle{astNode, kTestCapability};
    auto extensionStage =
        host::DocumentSourceExtensionOptimizable::create(getExpCtx(), std::move(handle));

    auto pipeline = Pipeline::create({extensionStage}, getExpCtx());
    auto bounds = extractDocsNeededBounds(*pipeline);

    ASSERT_TRUE(std::holds_alternative<docs_needed_bounds::NeedAll>(bounds.getMinBounds()));
    ASSERT_TRUE(std::holds_alternative<docs_needed_bounds::NeedAll>(bounds.getMaxBounds()));
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       ExtensionStageDocsNeededBoundsBlockingOverridesLimit) {
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        std::make_unique<sdk::shared_test_stages::CustomBoundsAstNode>(
            BSONObj(), BSON("effect" << "blocking")));
    AggStageAstNodeHandle handle{astNode, kTestCapability};
    auto extensionStage =
        host::DocumentSourceExtensionOptimizable::create(getExpCtx(), std::move(handle));

    auto limitStage = DocumentSourceLimit::create(getExpCtx(), 10);
    auto pipeline = Pipeline::create({extensionStage, limitStage}, getExpCtx());
    auto bounds = extractDocsNeededBounds(*pipeline);

    ASSERT_TRUE(std::holds_alternative<docs_needed_bounds::NeedAll>(bounds.getMinBounds()));
    ASSERT_TRUE(std::holds_alternative<docs_needed_bounds::NeedAll>(bounds.getMaxBounds()));
}

TEST_F(DocumentSourceExtensionOptimizableTest, ExtensionStageDocsNeededBoundsNoEffectWithLimit) {
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        std::make_unique<sdk::shared_test_stages::CustomBoundsAstNode>(
            BSONObj(), BSON("effect" << "noEffect")));
    AggStageAstNodeHandle handle{astNode, kTestCapability};
    auto extensionStage =
        host::DocumentSourceExtensionOptimizable::create(getExpCtx(), std::move(handle));

    auto limitStage = DocumentSourceLimit::create(getExpCtx(), 10);
    auto pipeline = Pipeline::create({extensionStage, limitStage}, getExpCtx());
    auto bounds = extractDocsNeededBounds(*pipeline);

    ASSERT_TRUE(std::holds_alternative<long long>(bounds.getMinBounds()));
    ASSERT_EQUALS(std::get<long long>(bounds.getMinBounds()), 10);
    ASSERT_TRUE(std::holds_alternative<long long>(bounds.getMaxBounds()));
    ASSERT_EQUALS(std::get<long long>(bounds.getMaxBounds()), 10);
}

TEST_F(DocumentSourceExtensionOptimizableTest, ExtensionStageDocsNeededBoundsNoEffectAlone) {
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        std::make_unique<sdk::shared_test_stages::CustomBoundsAstNode>(
            BSONObj(), BSON("effect" << "noEffect")));
    AggStageAstNodeHandle handle{astNode, kTestCapability};
    auto extensionStage =
        host::DocumentSourceExtensionOptimizable::create(getExpCtx(), std::move(handle));

    auto pipeline = Pipeline::create({extensionStage}, getExpCtx());
    auto bounds = extractDocsNeededBounds(*pipeline);

    ASSERT_TRUE(std::holds_alternative<docs_needed_bounds::Unknown>(bounds.getMinBounds()));
    ASSERT_TRUE(std::holds_alternative<docs_needed_bounds::Unknown>(bounds.getMaxBounds()));
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       ExtensionStageDocsNeededBoundsPossibleDecreaseWithLimit) {
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        std::make_unique<sdk::shared_test_stages::CustomBoundsAstNode>(
            BSONObj(), BSON("effect" << "possibleDecrease")));
    AggStageAstNodeHandle handle{astNode, kTestCapability};
    auto extensionStage =
        host::DocumentSourceExtensionOptimizable::create(getExpCtx(), std::move(handle));

    auto limitStage = DocumentSourceLimit::create(getExpCtx(), 10);
    auto pipeline = Pipeline::create({extensionStage, limitStage}, getExpCtx());
    auto bounds = extractDocsNeededBounds(*pipeline);

    ASSERT_TRUE(std::holds_alternative<long long>(bounds.getMinBounds()));
    ASSERT_EQUALS(std::get<long long>(bounds.getMinBounds()), 10);
    ASSERT_TRUE(std::holds_alternative<docs_needed_bounds::Unknown>(bounds.getMaxBounds()));
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       ExtensionStageDocsNeededBoundsPossibleDecreaseAlone) {
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        std::make_unique<sdk::shared_test_stages::CustomBoundsAstNode>(
            BSONObj(), BSON("effect" << "possibleDecrease")));
    AggStageAstNodeHandle handle{astNode, kTestCapability};
    auto extensionStage =
        host::DocumentSourceExtensionOptimizable::create(getExpCtx(), std::move(handle));

    auto pipeline = Pipeline::create({extensionStage}, getExpCtx());
    auto bounds = extractDocsNeededBounds(*pipeline);

    ASSERT_TRUE(std::holds_alternative<docs_needed_bounds::Unknown>(bounds.getMinBounds()));
    ASSERT_TRUE(std::holds_alternative<docs_needed_bounds::Unknown>(bounds.getMaxBounds()));
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       ExtensionStageDocsNeededBoundsPossibleIncreaseWithLimit) {
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        std::make_unique<sdk::shared_test_stages::CustomBoundsAstNode>(
            BSONObj(), BSON("effect" << "possibleIncrease")));
    AggStageAstNodeHandle handle{astNode, kTestCapability};
    auto extensionStage =
        host::DocumentSourceExtensionOptimizable::create(getExpCtx(), std::move(handle));

    auto limitStage = DocumentSourceLimit::create(getExpCtx(), 10);
    auto pipeline = Pipeline::create({extensionStage, limitStage}, getExpCtx());
    auto bounds = extractDocsNeededBounds(*pipeline);

    ASSERT_TRUE(std::holds_alternative<docs_needed_bounds::Unknown>(bounds.getMinBounds()));
    ASSERT_TRUE(std::holds_alternative<long long>(bounds.getMaxBounds()));
    ASSERT_EQUALS(std::get<long long>(bounds.getMaxBounds()), 10);
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       ExtensionStageDocsNeededBoundsPossibleIncreaseAlone) {
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        std::make_unique<sdk::shared_test_stages::CustomBoundsAstNode>(
            BSONObj(), BSON("effect" << "possibleIncrease")));
    AggStageAstNodeHandle handle{astNode, kTestCapability};
    auto extensionStage =
        host::DocumentSourceExtensionOptimizable::create(getExpCtx(), std::move(handle));

    auto pipeline = Pipeline::create({extensionStage}, getExpCtx());
    auto bounds = extractDocsNeededBounds(*pipeline);

    ASSERT_TRUE(std::holds_alternative<docs_needed_bounds::Unknown>(bounds.getMinBounds()));
    ASSERT_TRUE(std::holds_alternative<docs_needed_bounds::Unknown>(bounds.getMaxBounds()));
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       ExtensionStageDocsNeededBoundsExplicitUnknownWithLimit) {
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        std::make_unique<sdk::shared_test_stages::CustomBoundsAstNode>(
            BSONObj(), BSON("effect" << "unknown")));
    AggStageAstNodeHandle handle{astNode, kTestCapability};
    auto extensionStage =
        host::DocumentSourceExtensionOptimizable::create(getExpCtx(), std::move(handle));

    auto limitStage = DocumentSourceLimit::create(getExpCtx(), 10);
    auto pipeline = Pipeline::create({extensionStage, limitStage}, getExpCtx());
    auto bounds = extractDocsNeededBounds(*pipeline);

    ASSERT_TRUE(std::holds_alternative<docs_needed_bounds::Unknown>(bounds.getMinBounds()));
    ASSERT_TRUE(std::holds_alternative<docs_needed_bounds::Unknown>(bounds.getMaxBounds()));
}

TEST_F(DocumentSourceExtensionOptimizableTest, ExtensionStageDocsNeededBoundsExplicitUnknownAlone) {
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        std::make_unique<sdk::shared_test_stages::CustomBoundsAstNode>(
            BSONObj(), BSON("effect" << "unknown")));
    AggStageAstNodeHandle handle{astNode, kTestCapability};
    auto extensionStage =
        host::DocumentSourceExtensionOptimizable::create(getExpCtx(), std::move(handle));

    auto pipeline = Pipeline::create({extensionStage}, getExpCtx());
    auto bounds = extractDocsNeededBounds(*pipeline);

    ASSERT_TRUE(std::holds_alternative<docs_needed_bounds::Unknown>(bounds.getMinBounds()));
    ASSERT_TRUE(std::holds_alternative<docs_needed_bounds::Unknown>(bounds.getMaxBounds()));
}

// DocsNeededBounds callback tests for concrete limit/skip bounds.

TEST_F(DocumentSourceExtensionOptimizableTest, ExtensionStageDocsNeededBoundsLimit) {
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        std::make_unique<sdk::shared_test_stages::CustomBoundsAstNode>(
            BSONObj(), BSON("effect" << "limit" << "value" << 10)));
    AggStageAstNodeHandle handle{astNode, kTestCapability};
    auto extensionStage =
        host::DocumentSourceExtensionOptimizable::create(getExpCtx(), std::move(handle));

    auto pipeline = Pipeline::create({extensionStage}, getExpCtx());
    auto bounds = extractDocsNeededBounds(*pipeline);

    ASSERT_TRUE(std::holds_alternative<long long>(bounds.getMinBounds()));
    ASSERT_EQUALS(std::get<long long>(bounds.getMinBounds()), 10);
    ASSERT_TRUE(std::holds_alternative<long long>(bounds.getMaxBounds()));
    ASSERT_EQUALS(std::get<long long>(bounds.getMaxBounds()), 10);
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       ExtensionStageDocsNeededBoundsLimitWithSmallerDownstreamLimit) {
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        std::make_unique<sdk::shared_test_stages::CustomBoundsAstNode>(
            BSONObj(), BSON("effect" << "limit" << "value" << 10)));
    AggStageAstNodeHandle handle{astNode, kTestCapability};
    auto extensionStage =
        host::DocumentSourceExtensionOptimizable::create(getExpCtx(), std::move(handle));

    auto limitStage = DocumentSourceLimit::create(getExpCtx(), 5);
    auto pipeline = Pipeline::create({extensionStage, limitStage}, getExpCtx());
    auto bounds = extractDocsNeededBounds(*pipeline);

    ASSERT_TRUE(std::holds_alternative<long long>(bounds.getMinBounds()));
    ASSERT_EQUALS(std::get<long long>(bounds.getMinBounds()), 5);
    ASSERT_TRUE(std::holds_alternative<long long>(bounds.getMaxBounds()));
    ASSERT_EQUALS(std::get<long long>(bounds.getMaxBounds()), 5);
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       ExtensionStageDocsNeededBoundsLimitWithLargerDownstreamLimit) {
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        std::make_unique<sdk::shared_test_stages::CustomBoundsAstNode>(
            BSONObj(), BSON("effect" << "limit" << "value" << 5)));
    AggStageAstNodeHandle handle{astNode, kTestCapability};
    auto extensionStage =
        host::DocumentSourceExtensionOptimizable::create(getExpCtx(), std::move(handle));

    auto limitStage = DocumentSourceLimit::create(getExpCtx(), 10);
    // Pipeline: [ext_limit(5), $limit(10)]. Reverse walk: apply $limit(10) → min=10,max=10,
    // then apply ext_limit(5) → min=5,max=5 (smaller limit wins).
    auto pipeline = Pipeline::create({extensionStage, limitStage}, getExpCtx());
    auto bounds = extractDocsNeededBounds(*pipeline);

    ASSERT_TRUE(std::holds_alternative<long long>(bounds.getMinBounds()));
    ASSERT_EQUALS(std::get<long long>(bounds.getMinBounds()), 5);
    ASSERT_TRUE(std::holds_alternative<long long>(bounds.getMaxBounds()));
    ASSERT_EQUALS(std::get<long long>(bounds.getMaxBounds()), 5);
}

TEST_F(DocumentSourceExtensionOptimizableTest, ExtensionStageDocsNeededBoundsSkipWithLimit) {
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        std::make_unique<sdk::shared_test_stages::CustomBoundsAstNode>(
            BSONObj(), BSON("effect" << "skip" << "value" << 5)));
    AggStageAstNodeHandle handle{astNode, kTestCapability};
    auto extensionStage =
        host::DocumentSourceExtensionOptimizable::create(getExpCtx(), std::move(handle));

    auto limitStage = DocumentSourceLimit::create(getExpCtx(), 10);
    // Pipeline: [ext_skip(5), $limit(10)]. Reverse walk: apply $limit(10) → min=10,max=10,
    // then apply ext_skip(5) → min=15,max=15.
    auto pipeline = Pipeline::create({extensionStage, limitStage}, getExpCtx());
    auto bounds = extractDocsNeededBounds(*pipeline);

    ASSERT_TRUE(std::holds_alternative<long long>(bounds.getMinBounds()));
    ASSERT_EQUALS(std::get<long long>(bounds.getMinBounds()), 15);
    ASSERT_TRUE(std::holds_alternative<long long>(bounds.getMaxBounds()));
    ASSERT_EQUALS(std::get<long long>(bounds.getMaxBounds()), 15);
}

TEST_F(DocumentSourceExtensionOptimizableTest, ExtensionStageDocsNeededBoundsSkipAlone) {
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        std::make_unique<sdk::shared_test_stages::CustomBoundsAstNode>(
            BSONObj(), BSON("effect" << "skip" << "value" << 5)));
    AggStageAstNodeHandle handle{astNode, kTestCapability};
    auto extensionStage =
        host::DocumentSourceExtensionOptimizable::create(getExpCtx(), std::move(handle));

    auto pipeline = Pipeline::create({extensionStage}, getExpCtx());
    auto bounds = extractDocsNeededBounds(*pipeline);

    // Skip on Unknown bounds stays Unknown.
    ASSERT_TRUE(std::holds_alternative<docs_needed_bounds::Unknown>(bounds.getMinBounds()));
    ASSERT_TRUE(std::holds_alternative<docs_needed_bounds::Unknown>(bounds.getMaxBounds()));
}

// Test that a null callback return (empty BSONObj) defaults to Unknown, even with downstream limit.
TEST_F(DocumentSourceExtensionOptimizableTest,
       ExtensionStageDocsNeededBoundsNullCallbackDefaultsToUnknown) {
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        std::make_unique<sdk::shared_test_stages::CustomBoundsAstNode>(BSONObj(), BSONObj()));
    AggStageAstNodeHandle handle{astNode, kTestCapability};
    auto extensionStage =
        host::DocumentSourceExtensionOptimizable::create(getExpCtx(), std::move(handle));

    auto limitStage = DocumentSourceLimit::create(getExpCtx(), 10);
    auto pipeline = Pipeline::create({extensionStage, limitStage}, getExpCtx());
    auto bounds = extractDocsNeededBounds(*pipeline);

    ASSERT_TRUE(std::holds_alternative<docs_needed_bounds::Unknown>(bounds.getMinBounds()));
    ASSERT_TRUE(std::holds_alternative<docs_needed_bounds::Unknown>(bounds.getMaxBounds()));
}

// Two consecutive extension stages with concrete DocsNeededBounds compose correctly.
TEST_F(DocumentSourceExtensionOptimizableTest, ExtensionStageDocsNeededBoundsConsecutiveExtStages) {
    auto skipAstNode = new sdk::ExtensionAggStageAstNodeAdapter(
        std::make_unique<sdk::shared_test_stages::CustomBoundsAstNode>(
            BSONObj(), BSON("effect" << "skip" << "value" << 3)));
    AggStageAstNodeHandle skipHandle{skipAstNode, kTestCapability};
    auto skipExtensionStage =
        host::DocumentSourceExtensionOptimizable::create(getExpCtx(), std::move(skipHandle));

    auto limitAstNode = new sdk::ExtensionAggStageAstNodeAdapter(
        std::make_unique<sdk::shared_test_stages::CustomBoundsAstNode>(
            BSONObj(), BSON("effect" << "limit" << "value" << 7)));
    AggStageAstNodeHandle limitHandle{limitAstNode, kTestCapability};
    auto limitExtensionStage =
        host::DocumentSourceExtensionOptimizable::create(getExpCtx(), std::move(limitHandle));

    // Pipeline: [ext_skip(3), ext_limit(7)]. Reverse walk: ext_limit(7) -> (7, 7),
    // then ext_skip(3) -> (10, 10).
    auto pipeline = Pipeline::create({skipExtensionStage, limitExtensionStage}, getExpCtx());
    auto bounds = extractDocsNeededBounds(*pipeline);

    ASSERT_TRUE(std::holds_alternative<long long>(bounds.getMinBounds()));
    ASSERT_EQUALS(std::get<long long>(bounds.getMinBounds()), 10);
    ASSERT_TRUE(std::holds_alternative<long long>(bounds.getMaxBounds()));
    ASSERT_EQUALS(std::get<long long>(bounds.getMaxBounds()), 10);
}

// The IDL validator rejects a limit/skip effect that is missing the 'value' field.
DEATH_TEST_F(DocumentSourceExtensionOptimizableTestDeathTest,
             ExtensionStageDocsNeededBoundsLimitMissingValue,
             "519") {
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        std::make_unique<sdk::shared_test_stages::CustomBoundsAstNode>(BSONObj(),
                                                                       BSON("effect" << "limit")));
    AggStageAstNodeHandle handle{astNode, kTestCapability};
    auto extensionStage =
        host::DocumentSourceExtensionOptimizable::create(getExpCtx(), std::move(handle));

    auto pipeline = Pipeline::create({extensionStage}, getExpCtx());
    extractDocsNeededBounds(*pipeline);
}

DEATH_TEST_F(DocumentSourceExtensionOptimizableTestDeathTest,
             ExtensionStageDocsNeededBoundsSkipMissingValue,
             "519") {
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        std::make_unique<sdk::shared_test_stages::CustomBoundsAstNode>(BSONObj(),
                                                                       BSON("effect" << "skip")));
    AggStageAstNodeHandle handle{astNode, kTestCapability};
    auto extensionStage =
        host::DocumentSourceExtensionOptimizable::create(getExpCtx(), std::move(handle));

    auto pipeline = Pipeline::create({extensionStage}, getExpCtx());
    extractDocsNeededBounds(*pipeline);
}

// The IDL validator rejects an effect that erroneously specifies a 'value' field.
DEATH_TEST_F(DocumentSourceExtensionOptimizableTestDeathTest,
             ExtensionStageDocsNeededBoundsUnknownWithValue,
             "519") {
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        std::make_unique<sdk::shared_test_stages::CustomBoundsAstNode>(
            BSONObj(), BSON("effect" << "unknown" << "value" << 5)));
    AggStageAstNodeHandle handle{astNode, kTestCapability};
    auto extensionStage =
        host::DocumentSourceExtensionOptimizable::create(getExpCtx(), std::move(handle));

    auto pipeline = Pipeline::create({extensionStage}, getExpCtx());
    extractDocsNeededBounds(*pipeline);
}

// Tests for registerStageRules / _extensionRuleRegistry.

class StageRulesTest : public DocumentSourceExtensionOptimizableTest {
public:
    static constexpr std::string_view kStageName = "$testRulesStage"sv;

    inline static const PipelineRewriteRule kReorderRule{"reorderRule",
                                                         kPipelineRewriteRuleTagReordering};
    inline static const PipelineRewriteRule kInPlaceRule{"inPlaceRule",
                                                         kPipelineRewriteRuleTagInPlace};
    inline static const std::vector<PipelineRewriteRule> kBothRules{kReorderRule, kInPlaceRule};

    void tearDown() override {
        host::DocumentSourceExtensionOptimizable::unregisterStageRules_forTest(kStageName);
        DocumentSourceExtensionOptimizableTest::tearDown();
    }
};

TEST_F(StageRulesTest, RegisterStageRulesStoresMultipleRules) {
    host::DocumentSourceExtensionOptimizable::registerStageRules(kStageName, kBothRules);

    const auto* stored =
        host::DocumentSourceExtensionOptimizable::getStageRules_forTest(kStageName);
    ASSERT_TRUE(stored != nullptr);
    ASSERT_EQ(stored->size(), 2u);
    ASSERT_EQ((*stored)[0].name, kReorderRule.name);
    ASSERT_EQ((*stored)[0].tags, kReorderRule.tags);
    ASSERT_EQ((*stored)[1].name, kInPlaceRule.name);
    ASSERT_EQ((*stored)[1].tags, kInPlaceRule.tags);
}

TEST_F(StageRulesTest, UnregisteredStageHasNoRules) {
    ASSERT_TRUE(host::DocumentSourceExtensionOptimizable::getStageRules_forTest(kStageName) ==
                nullptr);
}

TEST_F(StageRulesTest, HostPortalRegisterStageRulesConvertsRules) {
    std::unique_ptr<host::HostPortal> hostPortal =
        std::make_unique<host::HostPortal>(kTestCapability);
    host_connector::HostPortalAdapter portal{1, "", std::move(hostPortal)};

    MongoExtensionPipelineRewriteRule cRules[2] = {
        {.name = {reinterpret_cast<const uint8_t*>(kReorderRule.name.data()),
                  kReorderRule.name.size()},
         .tags = kPipelineRewriteRuleTagReordering},
        {.name = {reinterpret_cast<const uint8_t*>(kInPlaceRule.name.data()),
                  kInPlaceRule.name.size()},
         .tags = kPipelineRewriteRuleTagInPlace},
    };
    MongoExtensionByteView stageNameView{reinterpret_cast<const uint8_t*>(kStageName.data()),
                                         kStageName.size()};

    portal.getImpl().registerStageRules(stageNameView, cRules, 2);

    const auto* stored =
        host::DocumentSourceExtensionOptimizable::getStageRules_forTest(kStageName);
    ASSERT_TRUE(stored != nullptr);
    ASSERT_EQ(stored->size(), 2u);
    ASSERT_EQ((*stored)[0].name, kReorderRule.name);
    ASSERT_EQ((*stored)[0].tags, kReorderRule.tags);
    ASSERT_EQ((*stored)[1].name, kInPlaceRule.name);
    ASSERT_EQ((*stored)[1].tags, kInPlaceRule.tags);
}

// Subclass that makes _registerStageRules accessible for testing.
class TestExtension : public sdk::Extension {
public:
    void initialize(const sdk::HostPortalHandle&) override {}

    template <class StageDescriptor>
    void callRegisterStageRules(const sdk::HostPortalHandle& portal,
                                const std::vector<PipelineRewriteRule>& rules) {
        _registerStageRules<StageDescriptor>(portal, rules);
    }
};

using TestStageDescriptor =
    sdk::TestStageDescriptor<"$testRulesStage",
                             sdk::shared_test_stages::TransformAggStageParseNode>;

TEST_F(StageRulesTest, RegisterStageRulesUassertsOnEmptyRules) {
    std::unique_ptr<host::HostPortal> hostPortal =
        std::make_unique<host::HostPortal>(kTestCapability);
    host_connector::HostPortalAdapter portal{1, "", std::move(hostPortal)};
    sdk::HostPortalHandle portalHandle{&portal, kTestCapability};

    TestExtension ext;
    ASSERT_THROWS_CODE(ext.callRegisterStageRules<TestStageDescriptor>(portalHandle, {}),
                       AssertionException,
                       12201400);
}

TEST_F(StageRulesTest, RegisterStageRulesUassertsOnDuplicateRuleName) {
    std::unique_ptr<host::HostPortal> hostPortal =
        std::make_unique<host::HostPortal>(kTestCapability);
    host_connector::HostPortalAdapter portal{1, "", std::move(hostPortal)};
    sdk::HostPortalHandle portalHandle{&portal, kTestCapability};

    TestExtension ext;
    ASSERT_THROWS_CODE(ext.callRegisterStageRules<TestStageDescriptor>(
                           portalHandle,
                           {PipelineRewriteRule{"myRule", kPipelineRewriteRuleTagReordering},
                            PipelineRewriteRule{"myRule", kPipelineRewriteRuleTagInPlace}}),
                       AssertionException,
                       12201404);
}

using StageRulesDeathTest = StageRulesTest;
DEATH_TEST_REGEX_F(StageRulesDeathTest, RegisterStageRulesTassertsOnDuplicateStage, "12201405") {
    host::DocumentSourceExtensionOptimizable::unregisterStageRules_forTest(kStageName);
    host::DocumentSourceExtensionOptimizable::registerStageRules(kStageName, kBothRules);
    // Second registration for the same stage must tassert.
    host::DocumentSourceExtensionOptimizable::registerStageRules(kStageName, kBothRules);
}

// A minimal logical stage that checks for interrupts and reports the operation deadline in its
// explain() output. Used to verify that DocumentSourceExtensionOptimizable correctly forwards
// the QueryExecutionContext to the logical stage's explain() method.
constexpr std::string_view kExplainWithExecutionContextStageName = "$explainWithExecutionContext";

class ExplainWithExecutionContextLogicalStage : public sdk::LogicalAggStage {
public:
    ExplainWithExecutionContextLogicalStage(std::string_view stageName,
                                            const mongo::BSONObj& arguments)
        : sdk::LogicalAggStage(stageName) {}

    mongo::BSONObj serialize() const override {
        return BSON(_name << BSONObj());
    }

    mongo::BSONObj explain(const sdk::QueryExecutionContextHandle& execCtx,
                           ::MongoExtensionExplainVerbosity) const override {
        auto interruptStatus = execCtx->checkForInterrupt();
        if (interruptStatus.getCode() != 0) {
            sdk_uasserted(interruptStatus.getCode(), std::string(interruptStatus.getReason()));
        }
        return BSON(_name << BSON("deadlineMs" << execCtx->getDeadlineTimestampMs()));
    }

    std::unique_ptr<sdk::ExecAggStageBase> compile() const override {
        return std::make_unique<sdk::TestExecStage>(_name, BSONObj());
    }

    boost::optional<sdk::DistributedPlanLogic> getDistributedPlanLogic() const override {
        return boost::none;
    }

    std::unique_ptr<sdk::LogicalAggStage> clone() const override {
        return std::make_unique<ExplainWithExecutionContextLogicalStage>(_name, BSONObj());
    }
};

DEFAULT_AST_NODE(ExplainWithExecutionContext);

auto makeExplainContextOptimizable(const boost::intrusive_ptr<ExpressionContext>& expCtx) {
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        std::make_unique<ExplainWithExecutionContextAstNode>(kExplainWithExecutionContextStageName,
                                                             BSONObj()));
    return host::DocumentSourceExtensionOptimizable::create(
        expCtx, AggStageAstNodeHandle(astNode, kTestCapability));
}

// With maxTimeMS set, the deadline reported by explain() should be approximately now + maxTimeMS.
TEST_F(DocumentSourceExtensionOptimizableTest, ExplainPropagatesDeadlineToLogicalStage) {
    auto optimizable = makeExplainContextOptimizable(getExpCtx());

    const Milliseconds maxTimeMs{60000};
    const auto beforeMs = Date_t::now().toMillisSinceEpoch();
    getOpCtx()->setDeadlineAfterNowBy(maxTimeMs, ErrorCodes::MaxTimeMSExpired);

    query_shape::SerializationOptions opts;
    opts.verbosity = ExplainOptions::Verbosity::kQueryPlanner;
    const auto result = optimizable->serialize(opts);
    const auto afterMs = Date_t::now().toMillisSinceEpoch();

    auto stageOutput = result.getDocument()
                           .toBson()[std::string(kExplainWithExecutionContextStageName)]
                           .embeddedObject();
    const auto deadlineMs = stageOutput["deadlineMs"].safeNumberLong();

    ASSERT_GTE(deadlineMs, beforeMs + maxTimeMs.count());
    // setDeadlineAfterNowBy() adds the clock's precision to the deadline, which in the case of
    // mongod/mongos is a 10ms precision. Here, we add 2 times that precision as a buffer to account
    // for the case that beforeMs and afterMs are the same (i.e serialize runs within 1ms).
    ASSERT_LTE(deadlineMs, afterMs + maxTimeMs.count() + 20LL);
}

// Without maxTimeMS, the deadline should be Date_t::max() (INT64_MAX ms).
TEST_F(DocumentSourceExtensionOptimizableTest, ExplainWithNoDeadlineReportsMaxDeadline) {
    auto optimizable = makeExplainContextOptimizable(getExpCtx());

    query_shape::SerializationOptions opts;
    opts.verbosity = ExplainOptions::Verbosity::kQueryPlanner;
    const auto result = optimizable->serialize(opts);

    auto stageOutput = result.getDocument()
                           .toBson()[std::string(kExplainWithExecutionContextStageName)]
                           .embeddedObject();
    const auto deadlineMs = stageOutput["deadlineMs"].safeNumberLong();

    ASSERT_EQ(deadlineMs, std::numeric_limits<int64_t>::max());
}

// A killed OperationContext causes checkForInterrupt() to return non-zero, and explain() should
// propagate that as a DBException with the interrupt code.
TEST_F(DocumentSourceExtensionOptimizableTest, ExplainDetectsInterrupt) {
    auto optimizable = makeExplainContextOptimizable(getExpCtx());

    getOpCtx()->markKilled(ErrorCodes::Interrupted);

    query_shape::SerializationOptions opts;
    opts.verbosity = ExplainOptions::Verbosity::kQueryPlanner;
    ASSERT_THROWS_CODE(optimizable->serialize(opts), DBException, ErrorCodes::Interrupted);
}

namespace {
/**
 * A LogicalAggStage that returns a non-empty filter from getFilter().
 */
class LogicalStageWithFilter : public sdk::shared_test_stages::TransformLogicalAggStage {
public:
    BSONObj getFilter() const override {
        return kFilter;
    }

    static const BSONObj kFilter;
};
const BSONObj LogicalStageWithFilter::kFilter = BSON("x" << 1);
}  // namespace

TEST_F(DocumentSourceExtensionOptimizableTest, GetQuery_SourceStageNoFilter) {
    unittest::ServerParameterGuard featureFlag{"featureFlagExtensionsOptimizations", true};
    auto logicalStage = new sdk::ExtensionLogicalAggStageAdapter(
        std::make_unique<sdk::shared_test_stages::TransformLogicalAggStage>());
    auto logicalStageHandle = LogicalAggStageHandle(logicalStage, kTestCapability);
    auto properties =
        MongoExtensionStaticProperties::parse(BSON("requiresInputDocSource" << false));
    auto optimizable = host::DocumentSourceExtensionOptimizable::create(
        getExpCtx(), std::move(logicalStageHandle), properties);

    ASSERT_FALSE(optimizable->hasQuery());
    ASSERT_BSONOBJ_EQ(optimizable->getQuery(), BSONObj());
}

TEST_F(DocumentSourceExtensionOptimizableTest, GetQuery_SourceStageWithFilter) {
    unittest::ServerParameterGuard featureFlag{"featureFlagExtensionsOptimizations", true};
    auto logicalStage =
        new sdk::ExtensionLogicalAggStageAdapter(std::make_unique<LogicalStageWithFilter>());
    auto logicalStageHandle = LogicalAggStageHandle(logicalStage, kTestCapability);
    auto properties =
        MongoExtensionStaticProperties::parse(BSON("requiresInputDocSource" << false));
    auto optimizable = host::DocumentSourceExtensionOptimizable::create(
        getExpCtx(), std::move(logicalStageHandle), properties);

    ASSERT_TRUE(optimizable->hasQuery());
    ASSERT_BSONOBJ_EQ(optimizable->getQuery(), LogicalStageWithFilter::kFilter);
}

TEST_F(DocumentSourceExtensionOptimizableTest, GetFilter_TransformStageWithFilter) {
    unittest::ServerParameterGuard featureFlag{"featureFlagExtensionsOptimizations", true};
    auto logicalStage =
        new sdk::ExtensionLogicalAggStageAdapter(std::make_unique<LogicalStageWithFilter>());
    auto logicalStageHandle = LogicalAggStageHandle(logicalStage, kTestCapability);
    // Default properties: requiresInputDocSource = true (transform stage).
    auto optimizable = host::DocumentSourceExtensionOptimizable::create(
        getExpCtx(), std::move(logicalStageHandle), MongoExtensionStaticProperties{});

    ASSERT_TRUE(optimizable->hasQuery());
    ASSERT_BSONOBJ_EQ(optimizable->getQuery(), LogicalStageWithFilter::kFilter);
}

namespace {
/**
 * A LogicalAggStage that declares a non-empty sort pattern via getSortPattern().
 */
class LogicalStageWithSortPattern : public sdk::shared_test_stages::TransformLogicalAggStage {
public:
    BSONObj getSortPattern() const override {
        return kSortPattern;
    }

    static const BSONObj kSortPattern;
};
const BSONObj LogicalStageWithSortPattern::kSortPattern = BSON("score" << -1);

/**
 * A transform logical stage whose distributed plan logic returns a non-empty merge sort pattern,
 * but does not declare sortKey in providedMetadataFields.
 */
class LogicalStageWithMergeSortPatternDPL
    : public sdk::shared_test_stages::TransformLogicalAggStage {
public:
    boost::optional<sdk::DistributedPlanLogic> getDistributedPlanLogic() const override {
        sdk::DistributedPlanLogic dpl;
        dpl.sortPattern = BSON("a" << 1);
        return dpl;
    }
};
}  // namespace

TEST_F(DocumentSourceExtensionOptimizableTest, GetSortPattern_ExtensionSortPatternPropagated) {
    auto logicalStage =
        new sdk::ExtensionLogicalAggStageAdapter(std::make_unique<LogicalStageWithSortPattern>());
    auto logicalStageHandle = LogicalAggStageHandle(logicalStage, kTestCapability);
    auto optimizable = host::DocumentSourceExtensionOptimizable::create(
        getExpCtx(), std::move(logicalStageHandle), MongoExtensionStaticProperties{});

    auto expected = SortPattern(LogicalStageWithSortPattern::kSortPattern, getExpCtx());
    ASSERT_EQ(optimizable->getSortPattern(), expected);
}

TEST_F(DocumentSourceExtensionOptimizableTest, GetSortPattern_EmptyWhenNotOverridden) {
    auto logicalStage = new sdk::ExtensionLogicalAggStageAdapter(
        std::make_unique<sdk::shared_test_stages::TransformLogicalAggStage>());
    auto logicalStageHandle = LogicalAggStageHandle(logicalStage, kTestCapability);
    auto optimizable = host::DocumentSourceExtensionOptimizable::create(
        getExpCtx(), std::move(logicalStageHandle), MongoExtensionStaticProperties{});

    ASSERT_TRUE(optimizable->getSortPattern().empty());
}

TEST_F(DocumentSourceExtensionOptimizableTest,
       DistributedPlanLogicWithMergeSortPatternButNoSortKeyMetadataThrows) {
    // A stage whose DPL returns a non-empty merge sort pattern must declare that it provides
    // sortKey metadata. This stage does not, so distributedPlanLogic() should throw.
    auto logicalStage = new sdk::ExtensionLogicalAggStageAdapter(
        std::make_unique<LogicalStageWithMergeSortPatternDPL>());
    auto logicalStageHandle = LogicalAggStageHandle(logicalStage, kTestCapability);
    auto optimizable = host::DocumentSourceExtensionOptimizable::create(
        getExpCtx(), std::move(logicalStageHandle), MongoExtensionStaticProperties{});

    ASSERT_THROWS_CODE(optimizable->distributedPlanLogic(nullptr), AssertionException, 12489101);
}

// ============================================================================
// In-$lookup IFR kickback for extension $search/$searchMeta stages.
// ============================================================================

class DocumentSourceExtensionOptimizableInLookupKickbackTest
    : public DocumentSourceExtensionOptimizableTest {
protected:
    void runKickbackCase(bool hybridFlagEnabled, std::string_view stageName, bool expectKickback) {
        unittest::ServerParameterGuard hybridFlag{"featureFlagExtensionsInsideHybridSearch",
                                                  hybridFlagEnabled};
        auto expCtx = getExpCtx();
        expCtx->setInLookup(true);

        auto initialCount = search_metrics::inLookupKickbackRetryCount.get();
        auto invokeCreate = [&] {
            auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
                std::make_unique<sdk::shared_test_stages::TransformAggStageAstNode>(stageName,
                                                                                    BSONObj()));
            return host::DocumentSourceExtensionOptimizable::create(
                expCtx, AggStageAstNodeHandle{astNode, kTestCapability});
        };

        if (expectKickback) {
            ASSERT_THROWS_CODE(invokeCreate(), DBException, ErrorCodes::IFRFlagRetry);
            ASSERT_EQ(search_metrics::inLookupKickbackRetryCount.get(), initialCount + 1);
        } else {
            ASSERT_DOES_NOT_THROW(invokeCreate());
            ASSERT_EQ(search_metrics::inLookupKickbackRetryCount.get(), initialCount);
        }
    }
};

TEST_F(DocumentSourceExtensionOptimizableInLookupKickbackTest, FiresForExtensionVectorSearch) {
    unittest::ServerParameterGuard hybridFlag{"featureFlagExtensionsInsideHybridSearch", false};
    auto expCtx = getExpCtx();
    expCtx->setInLookup(true);

    auto initialCount = vector_search_metrics::inLookupKickbackRetryCount.get();
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        std::make_unique<sdk::shared_test_stages::TransformAggStageAstNode>(
            search_helpers::kExtensionVectorSearchStageName, BSONObj()));

    ASSERT_THROWS_CODE(host::DocumentSourceExtensionOptimizable::create(
                           expCtx, AggStageAstNodeHandle{astNode, kTestCapability}),
                       DBException,
                       ErrorCodes::IFRFlagRetry);
    ASSERT_EQ(vector_search_metrics::inLookupKickbackRetryCount.get(), initialCount + 1);
}

TEST_F(DocumentSourceExtensionOptimizableInLookupKickbackTest, FiresForExtensionSearch) {
    runKickbackCase(/*hybridFlagEnabled=*/false,
                    "$_extensionSearch",
                    /*expectKickback=*/true);
}

TEST_F(DocumentSourceExtensionOptimizableInLookupKickbackTest, FiresForExtensionSearchMeta) {
    runKickbackCase(/*hybridFlagEnabled=*/false,
                    "$_extensionSearchMeta",
                    /*expectKickback=*/true);
}

TEST_F(DocumentSourceExtensionOptimizableInLookupKickbackTest, SkippedWhenHybridFlagEnabled) {
    runKickbackCase(/*hybridFlagEnabled=*/true,
                    "$_extensionSearch",
                    /*expectKickback=*/false);
}

TEST_F(DocumentSourceExtensionOptimizableInLookupKickbackTest, SkippedForNonSearchExtensionStage) {
    runKickbackCase(/*hybridFlagEnabled=*/false,
                    sdk::shared_test_stages::kTransformName,
                    /*expectKickback=*/false);
}

}  // namespace
}  // namespace mongo::extension
