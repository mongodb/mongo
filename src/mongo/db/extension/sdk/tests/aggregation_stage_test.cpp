// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/extension/sdk/aggregation_stage.h"

#include "mongo/base/error_codes.h"
#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/extension/host/aggregation_stage/ast_node.h"
#include "mongo/db/extension/host/catalog_context.h"
#include "mongo/db/extension/host/query_execution_context.h"
#include "mongo/db/extension/host_connector/adapter/host_services_adapter.h"
#include "mongo/db/extension/host_connector/adapter/query_execution_context_adapter.h"
#include "mongo/db/extension/host_connector/adapter/query_shape_opts_adapter.h"
#include "mongo/db/extension/public/api.h"
#include "mongo/db/extension/sdk/distributed_plan_logic.h"
#include "mongo/db/extension/sdk/dpl_array_container.h"
#include "mongo/db/extension/sdk/get_next_result.h"
#include "mongo/db/extension/sdk/query_shape_opts_handle.h"
#include "mongo/db/extension/sdk/raii_vector_to_abi_array.h"
#include "mongo/db/extension/sdk/tests/fruits_test_stage.h"
#include "mongo/db/extension/sdk/tests/sdk_test.h"
#include "mongo/db/extension/sdk/tests/shared_test_stages.h"
#include "mongo/db/extension/shared/array/abi_array_to_raii_vector.h"
#include "mongo/db/extension/shared/byte_buf_utils.h"
#include "mongo/db/extension/shared/handle/aggregation_stage/ast_node.h"
#include "mongo/db/extension/shared/handle/aggregation_stage/distributed_plan_logic.h"
#include "mongo/db/extension/shared/handle/aggregation_stage/dpl_array_container.h"
#include "mongo/db/extension/shared/handle/aggregation_stage/parse_node.h"
#include "mongo/db/extension/shared/handle/aggregation_stage/stage_descriptor.h"
#include "mongo/db/pipeline/expression_context_for_test.h"
#include "mongo/db/pipeline/pipeline.h"
#include "mongo/unittest/tassert_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"

#include <memory>
#include <string>
#include <string_view>

#include <boost/move/utility_core.hpp>
#include <boost/optional/optional.hpp>
#include <boost/smart_ptr/intrusive_ptr.hpp>

namespace mongo::extension::sdk {

namespace {
using namespace std::literals::string_view_literals;

template <class Variant>
const extension::AggStageAstNodeHandle& asAst(const Variant& v) {
    ASSERT_TRUE(std::holds_alternative<extension::AggStageAstNodeHandle>(v));
    return std::get<extension::AggStageAstNodeHandle>(v);
}

template <class Variant>
const extension::AggStageParseNodeHandle& asParse(const Variant& v) {
    ASSERT_TRUE(std::holds_alternative<extension::AggStageParseNodeHandle>(v));
    return std::get<extension::AggStageParseNodeHandle>(v);
}

class AggStageTest : public SdkTest {
public:
    void setUp() override {
        SdkTest::setUp();
        _execCtx = std::make_unique<host_connector::QueryExecutionContextAdapter>(
            std::make_unique<shared_test_stages::MockQueryExecutionContext>(), kTestCapability);
    }

    auto getExpCtx() {
        return _expCtx;
    }

    std::unique_ptr<host_connector::QueryExecutionContextAdapter> _execCtx;
    boost::intrusive_ptr<ExpressionContextForTest> _expCtx = new ExpressionContextForTest();
};

TEST_F(AggStageTest, CountingParseExpansionSucceedsTest) {
    auto countingParseNode =
        new ExtensionAggStageParseNodeAdapter(shared_test_stages::CountingParse::make());
    auto handle = extension::AggStageParseNodeHandle{countingParseNode, kTestCapability};

    auto expanded = handle->expand();
    ASSERT_EQUALS(expanded.size(), 1);

    const auto& astHandle = asAst(expanded[0]);
    ASSERT_EQ(astHandle->getName(), stringViewToStringData(shared_test_stages::kCountingName));
}

TEST_F(AggStageTest, NestedExpansionSucceedsTest) {
    auto nestedDesugarParseNode = new ExtensionAggStageParseNodeAdapter(
        shared_test_stages::NestedDesugaringParseNode::make());
    auto handle = extension::AggStageParseNodeHandle{nestedDesugarParseNode, kTestCapability};

    auto expanded = handle->expand();
    ASSERT_EQUALS(expanded.size(), 2);

    // First element is the AstNode.
    const auto& firstAstHandle = asAst(expanded[0]);
    ASSERT_EQ(firstAstHandle->getName(), stringViewToStringData(shared_test_stages::kCountingName));

    // Second element is the nested ParseNode.
    const auto& nestedParseHandle = asParse(expanded[1]);
    ASSERT_EQ(nestedParseHandle->getName(),
              stringViewToStringData(shared_test_stages::kCountingName));

    // Expand the nested node.
    auto nestedExpanded = nestedParseHandle->expand();
    ASSERT_EQUALS(nestedExpanded.size(), 1);

    const auto& nestedAstHandle = asAst(nestedExpanded[0]);
    ASSERT_EQ(nestedAstHandle->getName(),
              stringViewToStringData(shared_test_stages::kCountingName));
}

TEST_F(AggStageTest, ExpansionToHostParseNodeSucceeds) {
    auto expandToHostParseNode = std::make_unique<ExtensionAggStageParseNodeAdapter>(
        shared_test_stages::ExpandToHostParseNode::make());

    // Transfer ownership from the SDK-style unique_ptr to the OwnedHandle.
    auto handle =
        extension::AggStageParseNodeHandle{expandToHostParseNode.release(), kTestCapability};

    auto expanded = handle->expand();
    ASSERT_EQUALS(expanded.size(), 1);

    ASSERT_TRUE(std::holds_alternative<extension::AggStageParseNodeHandle>(expanded[0]));

    const auto& expandHandle = asParse(expanded[0]);
    ASSERT_EQUALS(expandHandle->getName(),
                  stringViewToStringData(shared_test_stages::kExpandToHostName));
}

TEST_F(AggStageTest, ExpansionToIdLookupSucceeds) {
    // ExpandToHostAstParseNode expands to a host-allocated $_internalSearchIdLookup AST node.
    auto expandToIdLookupAstNode = std::make_unique<ExtensionAggStageParseNodeAdapter>(
        shared_test_stages::ExpandToHostAstParseNode::make());

    // Transfer ownership from the SDK-style unique_ptr to the OwnedHandle.
    auto handle =
        extension::AggStageParseNodeHandle{expandToIdLookupAstNode.release(), kTestCapability};

    auto expanded = handle->expand();
    ASSERT_EQUALS(expanded.size(), 1);

    ASSERT_TRUE(std::holds_alternative<extension::AggStageAstNodeHandle>(expanded[0]));

    const auto& expandHandle = asAst(expanded[0]);
    ASSERT_EQUALS(expandHandle->getName(), "$_internalSearchIdLookup");
}

TEST_F(AggStageTest, HandlesPreventMemoryLeaksOnSuccess) {
    shared_test_stages::CountingAst::alive = 0;
    shared_test_stages::CountingParse::alive = 0;

    auto nestedDesugarParseNode = new ExtensionAggStageParseNodeAdapter(
        shared_test_stages::NestedDesugaringParseNode::make());

    {
        auto handle = extension::AggStageParseNodeHandle{nestedDesugarParseNode, kTestCapability};

        [[maybe_unused]] auto expanded = handle->expand();
        ASSERT_EQUALS(shared_test_stages::CountingAst::alive, 1);
        ASSERT_EQUALS(shared_test_stages::CountingParse::alive, 1);
    }

    // Assert that the result of expand(), a vector of VariantNodeHandles, is properly cleaned up
    // once it goes out of scope.
    ASSERT_EQUALS(shared_test_stages::CountingAst::alive, 0);
    ASSERT_EQUALS(shared_test_stages::CountingParse::alive, 0);
}

TEST_F(AggStageTest, HandlesPreventMemoryLeaksOnFailure) {
    shared_test_stages::CountingAst::alive = 0;
    shared_test_stages::CountingParse::alive = 0;

    auto nestedDesugarParseNode = new ExtensionAggStageParseNodeAdapter(
        shared_test_stages::NestedDesugaringParseNode::make());

    auto handle = extension::AggStageParseNodeHandle{nestedDesugarParseNode, kTestCapability};

    auto failExpand = globalFailPointRegistry().find("failExtensionExpand");
    failExpand->setMode(FailPoint::skip, 1);

    ASSERT_THROWS_CODE(
        [&] {
            [[maybe_unused]] auto expanded = handle->expand();
        }(),
        DBException,
        11113805);

    // Assert that the result of expand(), a vector of VariantNodeHandles, is properly cleaned up
    // after an exception is thrown.
    ASSERT_EQUALS(shared_test_stages::CountingAst::alive, 0);
    ASSERT_EQUALS(shared_test_stages::CountingParse::alive, 0);

    failExpand->setMode(FailPoint::off, 0);
}

TEST_F(AggStageTest, ExtExpandPreventsMemoryLeaksOnFailure) {
    shared_test_stages::CountingAst::alive = 0;
    shared_test_stages::CountingParse::alive = 0;

    auto nestedDesugarParseNode = new ExtensionAggStageParseNodeAdapter(
        shared_test_stages::NestedDesugaringParseNode::make());
    auto handle = extension::AggStageParseNodeHandle{nestedDesugarParseNode, kTestCapability};

    auto failExpand = globalFailPointRegistry().find("failVariantNodeConversion");
    failExpand->setMode(FailPoint::skip, 1);

    ASSERT_THROWS_CODE(
        [&] {
            [[maybe_unused]] auto expanded = handle->expand();
        }(),
        DBException,
        11197200);

    ASSERT_EQUALS(shared_test_stages::CountingAst::alive, 0);
    ASSERT_EQUALS(shared_test_stages::CountingParse::alive, 0);

    failExpand->setMode(FailPoint::off, 0);
}

TEST_F(AggStageTest, TransformAstNodeTest) {
    auto transformAggStageAstNode =
        new ExtensionAggStageAstNodeAdapter(shared_test_stages::TransformAggStageAstNode::make());
    auto handle = extension::AggStageAstNodeHandle{transformAggStageAstNode, kTestCapability};

    QueryTestServiceContext testCtx;
    auto opCtx = testCtx.makeOperationContext();
    auto expCtx = make_intrusive<ExpressionContextForTest>(
        opCtx.get(),
        NamespaceString::createNamespaceString_forTest("test"sv, "namespace"sv),
        SerializationContext());
    const auto catalogContext = mongo::extension::host::CatalogContext(*expCtx);
    [[maybe_unused]] auto logicalStageHandle = handle->promote(catalogContext.getAsBoundaryType());
}

TEST_F(AggStageTest, TransformAstNodeWithDefaultGetPropertiesSucceeds) {
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        sdk::shared_test_stages::TransformAggStageAstNode::make());
    auto handle = AggStageAstNodeHandle{astNode, kTestCapability};
    auto props = handle->getProperties();
    ASSERT_EQ(props.getPosition(), MongoExtensionPositionRequirementEnum::kNone);
    ASSERT_EQ(props.getHostType(), MongoExtensionHostTypeRequirementEnum::kNone);
    ASSERT_EQ(props.getRequiresInputDocSource(), true);
    ASSERT_FALSE(props.getRequiredMetadataFields().has_value());
    ASSERT_FALSE(props.getProvidedMetadataFields().has_value());
    ASSERT_TRUE(props.getPreservesUpstreamMetadata());
}

TEST_F(AggStageTest, NonePosAstNodeSucceeds) {
    auto nonePosProperties = BSON("position" << "none");
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        std::make_unique<sdk::shared_test_stages::CustomPropertiesAstNode>(nonePosProperties));
    auto handle = AggStageAstNodeHandle{astNode, kTestCapability};
    auto props = handle->getProperties();
    ASSERT_EQ(props.getPosition(), MongoExtensionPositionRequirementEnum::kNone);
}

TEST_F(AggStageTest, FirstPosAstNodeSucceeds) {
    auto firstPosProperties = BSON("position" << "first");
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        std::make_unique<sdk::shared_test_stages::CustomPropertiesAstNode>(firstPosProperties));
    auto handle = AggStageAstNodeHandle{astNode, kTestCapability};
    auto props = handle->getProperties();
    ASSERT_EQ(props.getPosition(), MongoExtensionPositionRequirementEnum::kFirst);
}

TEST_F(AggStageTest, LastPosAstNodeSucceeds) {
    auto lastPosProperties = BSON("position" << "last");
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        std::make_unique<sdk::shared_test_stages::CustomPropertiesAstNode>(lastPosProperties));
    auto handle = AggStageAstNodeHandle{astNode, kTestCapability};
    auto props = handle->getProperties();
    ASSERT_EQ(props.getPosition(), MongoExtensionPositionRequirementEnum::kLast);
}

TEST_F(AggStageTest, BadPosAstNodeFails) {
    auto badPosProperties = BSON("position" << "bogus");
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        std::make_unique<sdk::shared_test_stages::CustomPropertiesAstNode>(badPosProperties));
    auto handle = AggStageAstNodeHandle{astNode, kTestCapability};
    ASSERT_THROWS_CODE(handle->getProperties(), DBException, ErrorCodes::BadValue);
}

TEST_F(AggStageTest, BadPosTypeAstNodeFails) {
    auto badPosTypeProperties = BSON("position" << BSONArray(BSON_ARRAY(1)));
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        std::make_unique<sdk::shared_test_stages::CustomPropertiesAstNode>(badPosTypeProperties));
    auto handle = AggStageAstNodeHandle{astNode, kTestCapability};
    ASSERT_THROWS_CODE(handle->getProperties(), DBException, ErrorCodes::TypeMismatch);
}

TEST_F(AggStageTest, UnknownPropertyAstNodeIsIgnored) {
    auto unknownProperties = BSON("unknownProperty" << "null");
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        std::make_unique<sdk::shared_test_stages::CustomPropertiesAstNode>(unknownProperties));
    auto handle = AggStageAstNodeHandle{astNode, kTestCapability};
    auto props = handle->getProperties();
    ASSERT_EQ(props.getPosition(), MongoExtensionPositionRequirementEnum::kNone);
}

TEST_F(AggStageTest, SubPipelineRequirementPropertiesDefaultValues) {
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        std::make_unique<sdk::shared_test_stages::CustomPropertiesAstNode>(BSONObj()));
    auto handle = AggStageAstNodeHandle{astNode, kTestCapability};
    auto props = handle->getProperties();
    ASSERT_TRUE(props.getAllowedInUnionWith());
    ASSERT_TRUE(props.getAllowedInLookup());
    ASSERT_TRUE(props.getAllowedInFacet());
}

TEST_F(AggStageTest, SubPipelineRequirementProperties) {
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        std::make_unique<sdk::shared_test_stages::CustomPropertiesAstNode>(
            BSON("allowedInUnionWith" << false << "allowedInLookup" << false << "allowedInFacet"
                                      << false)));
    auto handle = AggStageAstNodeHandle{astNode, kTestCapability};
    auto props = handle->getProperties();
    ASSERT_FALSE(props.getAllowedInUnionWith());
    ASSERT_FALSE(props.getAllowedInLookup());
    ASSERT_FALSE(props.getAllowedInFacet());
}

TEST_F(AggStageTest, TransformAggStageAstNodeSucceeds) {
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        sdk::shared_test_stages::TransformAggStageAstNode::make());
    auto handle = AggStageAstNodeHandle{astNode, kTestCapability};
    auto props = handle->getProperties();
    ASSERT_EQ(props.getRequiresInputDocSource(), true);
}

TEST_F(AggStageTest, SearchLikeSourceAggStageAstNodeSucceeds) {
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        sdk::shared_test_stages::SearchLikeSourceAggStageAstNode::make());
    auto handle = AggStageAstNodeHandle{astNode, kTestCapability};
    auto props = handle->getProperties();
    ASSERT_EQ(props.getPosition(), MongoExtensionPositionRequirementEnum::kFirst);
    ASSERT_EQ(props.getHostType(), MongoExtensionHostTypeRequirementEnum::kTargetedShards);
    ASSERT_FALSE(props.getRequiresInputDocSource());
    ASSERT_FALSE(props.getPreservesUpstreamMetadata());

    const auto requiredFields = props.getRequiredMetadataFields();
    const auto providedFields = props.getProvidedMetadataFields();

    ASSERT_TRUE(requiredFields.has_value());
    ASSERT_EQ(requiredFields->size(), 1u);
    ASSERT_EQ((*requiredFields)[0], "score");

    ASSERT_TRUE(providedFields.has_value());
    ASSERT_EQ(providedFields->size(), 1u);
    ASSERT_EQ((*providedFields)[0], "searchHighlights");
}

TEST_F(AggStageTest, BadRequiresInputDocSourceTypeAggStageAstNodeFails) {
    auto badRequiresInputDocSourceTypeProperties =
        BSON("requiresInputDocSource" << BSONArray(BSON_ARRAY(1)));
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        std::make_unique<sdk::shared_test_stages::CustomPropertiesAstNode>(
            badRequiresInputDocSourceTypeProperties));
    auto handle = AggStageAstNodeHandle{astNode, kTestCapability};
    ASSERT_THROWS_CODE(handle->getProperties(), DBException, ErrorCodes::TypeMismatch);
}

TEST_F(AggStageTest, InvalidResourcePatternRequiredPrivilegesAggStageAstNodeFails) {
    auto invalidResourcePatternRequiredPrivileges =
        BSON("requiredPrivileges" << BSON_ARRAY(
                 BSON("resourcePattern" << "invalid"
                                        << "actions" << BSON_ARRAY(BSON("action" << "find")))));
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        std::make_unique<sdk::shared_test_stages::CustomPropertiesAstNode>(
            invalidResourcePatternRequiredPrivileges));
    auto handle = AggStageAstNodeHandle{astNode, kTestCapability};
    ASSERT_THROWS_CODE(handle->getProperties(), DBException, ErrorCodes::BadValue);
}

TEST_F(AggStageTest, InvalidActionTypeRequiredPrivilegesAggStageAstNodeFails) {
    auto invalidActionTypeRequiredPrivileges =
        BSON("requiredPrivileges" << BSON_ARRAY(
                 BSON("resourcePattern" << "namespace"
                                        << "actions" << BSON_ARRAY(BSON("action" << "update")))));
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        std::make_unique<sdk::shared_test_stages::CustomPropertiesAstNode>(
            invalidActionTypeRequiredPrivileges));
    auto handle = AggStageAstNodeHandle{astNode, kTestCapability};
    ASSERT_THROWS_CODE(handle->getProperties(), DBException, ErrorCodes::BadValue);
}

TEST_F(AggStageTest, BadTypeRequiredPrivilegesAstNodeFails) {
    auto badTypeRequiredPrivileges =
        BSON("requiredPrivileges" << BSON("resourcePattern"
                                          << "namespace"
                                          << "actions" << BSON_ARRAY(BSON("action" << "find"))));
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        std::make_unique<sdk::shared_test_stages::CustomPropertiesAstNode>(
            badTypeRequiredPrivileges));
    auto handle = AggStageAstNodeHandle{astNode, kTestCapability};
    ASSERT_THROWS_CODE(handle->getProperties(), DBException, ErrorCodes::TypeMismatch);
}

TEST_F(AggStageTest, MissingResourcePatternRequiredPrivilegesAggStageAstNodeFails) {
    auto missingResourcePatternRequiredPrivileges =
        BSON("requiredPrivileges" << BSON_ARRAY(
                 BSON("actions" << BSON_ARRAY(BSON("action" << "find")))));
    auto astNode = new sdk::ExtensionAggStageAstNodeAdapter(
        std::make_unique<sdk::shared_test_stages::CustomPropertiesAstNode>(
            missingResourcePatternRequiredPrivileges));
    auto handle = AggStageAstNodeHandle{astNode, kTestCapability};
    ASSERT_THROWS_CODE(handle->getProperties(), DBException, ErrorCodes::IDLFailedToParse);
}

class SimpleSerializationLogicalStage
    : public sdk::TestLogicalStage<sdk::shared_test_stages::TransformExecAggStage> {
public:
    static constexpr std::string_view kStageName = "$simpleSerialization";
    static constexpr std::string_view kStageSpec = "mongodb";

    SimpleSerializationLogicalStage()
        : sdk::TestLogicalStage<sdk::shared_test_stages::TransformExecAggStage>(kStageName,
                                                                                BSONObj()) {}

    BSONObj serialize() const override {
        return BSON(kStageName << kStageSpec);
    }

    BSONObj explain(const QueryExecutionContextHandle&,
                    ::MongoExtensionExplainVerbosity verbosity) const override {
        return BSON(kStageName << verbosity);
    }

    std::unique_ptr<extension::sdk::LogicalAggStage> clone() const override {
        return make();
    }

    static inline std::unique_ptr<extension::sdk::LogicalAggStage> make() {
        return std::make_unique<SimpleSerializationLogicalStage>();
    }
};

TEST_F(AggStageTest, SimpleSerializationSucceeds) {
    auto logicalStage = new extension::sdk::ExtensionLogicalAggStageAdapter(
        SimpleSerializationLogicalStage::make());
    auto handle = extension::LogicalAggStageHandle{logicalStage, kTestCapability};

    auto serialized = handle->serialize();
    ASSERT_BSONOBJ_EQ(BSON(SimpleSerializationLogicalStage::kStageName
                           << SimpleSerializationLogicalStage::kStageSpec),
                      serialized);
}

// Every handle a handle vends must carry the same negotiated version. A child handle cannot
// recover the version on its own, so one coming back at a different version means the negotiated
// version stopped propagating at that call and the child would be read against the wrong vtable
// layout.
TEST_F(AggStageTest, VendedHandlesCarryTheNegotiatedCapability) {
    const auto expected = kTestCapability.toString();

    auto astNode = new extension::sdk::ExtensionAggStageAstNodeAdapter(
        shared_test_stages::TransformAggStageAstNode::make());
    auto astHandle = extension::AggStageAstNodeHandle{astNode, kTestCapability};
    ASSERT_EQ(astHandle->getCapabilityVersion().toString(), expected);

    // AstNode -> AstNode, and AstNode -> LogicalAggStage.
    ASSERT_EQ(astHandle->clone()->getCapabilityVersion().toString(), expected);

    auto logicalStage = new extension::sdk::ExtensionLogicalAggStageAdapter(
        shared_test_stages::TransformLogicalAggStage::make());
    auto logicalHandle = extension::LogicalAggStageHandle{logicalStage, kTestCapability};
    ASSERT_EQ(logicalHandle->getCapabilityVersion().toString(), expected);

    // LogicalAggStage -> LogicalAggStage, and LogicalAggStage -> ExecAggStage.
    ASSERT_EQ(logicalHandle->clone()->getCapabilityVersion().toString(), expected);
    ASSERT_EQ(logicalHandle->compile()->getCapabilityVersion().toString(), expected);

    // Descriptor -> ParseNode.
    auto descriptor = std::make_unique<extension::sdk::ExtensionAggStageDescriptorAdapter>(
        shared_test_stages::TransformAggStageDescriptor::make());
    auto descriptorHandle = extension::AggStageDescriptorHandle{descriptor.get(), kTestCapability};
    auto parsed = descriptorHandle->parse(
        BSON(shared_test_stages::TransformAggStageDescriptor::kStageName << BSON("foo" << true)));
    ASSERT_EQ(parsed->getCapabilityVersion().toString(), expected);
}

TEST_F(AggStageTest, ExplainQueryPlanner) {
    auto logicalStage = new extension::sdk::ExtensionLogicalAggStageAdapter(
        SimpleSerializationLogicalStage::make());
    auto handle = extension::LogicalAggStageHandle{logicalStage, kTestCapability};
    host_connector::QueryExecutionContextAdapter ctxAdapter(
        std::make_unique<shared_test_stages::MockQueryExecutionContext>(), kTestCapability);

    // Test that different verbosity levels can be passed through to the extension implementation
    // correctly.
    {
        auto output = handle->explain(ctxAdapter, ExplainOptions::Verbosity::kQueryPlanner);
        ASSERT_BSONOBJ_EQ(BSON(SimpleSerializationLogicalStage::kStageName
                               << ::MongoExtensionExplainVerbosity::kQueryPlanner),
                          output);
    }

    {
        auto output = handle->explain(ctxAdapter, ExplainOptions::Verbosity::kExecStats);
        ASSERT_BSONOBJ_EQ(BSON(SimpleSerializationLogicalStage::kStageName
                               << ::MongoExtensionExplainVerbosity::kExecStats),
                          output);
    }

    {
        auto output = handle->explain(ctxAdapter, ExplainOptions::Verbosity::kExecAllPlans);
        ASSERT_BSONOBJ_EQ(BSON(SimpleSerializationLogicalStage::kStageName
                               << ::MongoExtensionExplainVerbosity::kExecAllPlans),
                          output);
    }
}


TEST_F(AggStageTest, ExplainExecutionStats) {
    auto validExecAggStage = new extension::sdk::ExtensionExecAggStageAdapter(
        shared_test_stages::ValidExtensionExecAggStage::make());
    auto handle = extension::ExecAggStageHandle{validExecAggStage, kTestCapability};
    host_connector::QueryExecutionContextAdapter ctxAdapter(
        std::make_unique<shared_test_stages::MockQueryExecutionContext>(), kTestCapability);

    // Test that different verbosity levels can be passed through to the extension implementation
    // correctly.
    {
        auto output = handle->explain(ctxAdapter, ExplainOptions::Verbosity::kQueryPlanner);
        ASSERT_BSONOBJ_EQ(BSON("execField" << "execMetric" << "verbosity"
                                           << ::MongoExtensionExplainVerbosity::kQueryPlanner),
                          output);
    }

    {
        auto output = handle->explain(ctxAdapter, ExplainOptions::Verbosity::kExecStats);
        ASSERT_BSONOBJ_EQ(BSON("execField" << "execMetric" << "verbosity"
                                           << ::MongoExtensionExplainVerbosity::kExecStats),
                          output);
    }

    {
        auto output = handle->explain(ctxAdapter, ExplainOptions::Verbosity::kExecAllPlans);
        ASSERT_BSONOBJ_EQ(BSON("execField" << "execMetric" << "verbosity"
                                           << ::MongoExtensionExplainVerbosity::kExecAllPlans),
                          output);
    }
}

class SimpleQueryShapeParseNode : public sdk::AggStageParseNode {
public:
    static constexpr std::string_view kStageName = "$simpleQueryShape";
    static constexpr std::string_view kStageSpec = "mongodb";

    SimpleQueryShapeParseNode() : sdk::AggStageParseNode(kStageName) {}

    size_t getExpandedSize() const override {
        return 0;
    }

    std::vector<VariantNodeHandle> expand() const override {
        return {};
    }

    BSONObj getQueryShape(const sdk::QueryShapeOptsHandle& ctx) const override {
        return BSON(kStageName << kStageSpec);
    }

    std::unique_ptr<AggStageParseNode> clone() const override {
        return std::make_unique<SimpleQueryShapeParseNode>();
    }

    static inline std::unique_ptr<sdk::AggStageParseNode> make() {
        return std::make_unique<SimpleQueryShapeParseNode>();
    }
};

TEST_F(AggStageTest, SimpleComputeQueryShapeSucceeds) {
    auto parseNode =
        new extension::sdk::ExtensionAggStageParseNodeAdapter(SimpleQueryShapeParseNode::make());
    auto handle = extension::AggStageParseNodeHandle{parseNode, kTestCapability};

    query_shape::SerializationOptions opts{};
    extension::host_connector::QueryShapeOptsAdapter adapter{&opts, getExpCtx(), kTestCapability};
    auto queryShape = handle->getQueryShape(adapter);
    ASSERT_BSONOBJ_EQ(
        BSON(SimpleQueryShapeParseNode::kStageName << SimpleQueryShapeParseNode::kStageSpec),
        queryShape);
}

class IdentifierQueryShapeParseNode : public sdk::AggStageParseNode {
public:
    static constexpr std::string_view kStageName = "$identifierQueryShape";
    static constexpr std::string_view kIndexFieldName = "index";
    static constexpr std::string_view kIndexValue = "identifier";

    IdentifierQueryShapeParseNode() : sdk::AggStageParseNode(kStageName) {}

    size_t getExpandedSize() const override {
        return 0;
    }

    std::vector<VariantNodeHandle> expand() const override {
        return {};
    }

    BSONObj getQueryShape(const sdk::QueryShapeOptsHandle& ctxHandle) const override {
        BSONObjBuilder builder;

        builder.append(kIndexFieldName, ctxHandle->serializeIdentifier(std::string(kIndexValue)));

        return BSON(kStageName << builder.obj());
    }

    std::unique_ptr<AggStageParseNode> clone() const override {
        return std::make_unique<IdentifierQueryShapeParseNode>();
    }

    static inline std::unique_ptr<sdk::AggStageParseNode> make() {
        return std::make_unique<IdentifierQueryShapeParseNode>();
    }

    static std::string applyHmacForTest(std::string_view sd) {
        return "REDACT_" + std::string{sd};
    }
};

TEST_F(AggStageTest, SerializingIdentifierQueryShapeSucceedsWithNoTransformation) {
    auto parseNode = new ExtensionAggStageParseNodeAdapter(IdentifierQueryShapeParseNode::make());

    auto handle = extension::AggStageParseNodeHandle{parseNode, kTestCapability};

    query_shape::SerializationOptions opts{};
    extension::host_connector::QueryShapeOptsAdapter adapter{&opts, getExpCtx(), kTestCapability};
    auto queryShape = handle->getQueryShape(adapter);
    ASSERT_BSONOBJ_EQ(BSON(IdentifierQueryShapeParseNode::kStageName
                           << BSON(IdentifierQueryShapeParseNode::kIndexFieldName
                                   << IdentifierQueryShapeParseNode::kIndexValue)),
                      queryShape);
}

TEST_F(AggStageTest, SerializingIdentifierQueryShapeSucceedsWithTransformation) {
    auto parseNode = new ExtensionAggStageParseNodeAdapter(IdentifierQueryShapeParseNode::make());
    auto handle = extension::AggStageParseNodeHandle{parseNode, kTestCapability};

    query_shape::SerializationOptions opts =
        query_shape::SerializationOptions::kDebugQueryShapeSerializeOptions;
    opts.transformIdentifiers = true;
    opts.transformIdentifiersCallback = IdentifierQueryShapeParseNode::applyHmacForTest;

    extension::host_connector::QueryShapeOptsAdapter adapter{&opts, getExpCtx(), kTestCapability};
    auto queryShape = handle->getQueryShape(adapter);
    ASSERT_BSONOBJ_EQ(BSON(IdentifierQueryShapeParseNode::kStageName
                           << BSON(IdentifierQueryShapeParseNode::kIndexFieldName
                                   << IdentifierQueryShapeParseNode::applyHmacForTest(
                                          IdentifierQueryShapeParseNode::kIndexValue))),
                      queryShape);
}

TEST_F(AggStageTest, DesugarToEmptyDescriptorParseTest) {
    auto descriptor = std::make_unique<ExtensionAggStageDescriptorAdapter>(
        shared_test_stages::TransformAggStageDescriptor::make());
    auto handle = extension::AggStageDescriptorHandle{descriptor.get(), kTestCapability};

    BSONObj stageBson =
        BSON(shared_test_stages::TransformAggStageDescriptor::kStageName << BSON("foo" << true));
    auto parseNodeHandle = handle->parse(stageBson);

    auto expanded = parseNodeHandle->expand();

    ASSERT_EQUALS(expanded.size(), 1);
    ASSERT_TRUE(std::holds_alternative<extension::AggStageAstNodeHandle>(expanded[0]));
}

TEST_F(AggStageTest, SourceStageParseTest) {
    auto descriptor = std::make_unique<ExtensionAggStageDescriptorAdapter>(
        std::make_unique<shared_test_stages::FruitsAsDocumentsSourceStageDescriptor>());
    auto handle = extension::AggStageDescriptorHandle{descriptor.get(), kTestCapability};

    BSONObj stageBson =
        BSON(shared_test_stages::FruitsAsDocumentsSourceStageDescriptor::kStageName << BSONObj());
    auto parseNodeHandle = handle->parse(stageBson);
    ASSERT_EQ(shared_test_stages::FruitsAsDocumentsSourceStageDescriptor::kStageName,
              handle->getName());
}

class FieldPathQueryShapeParseNode : public sdk::AggStageParseNode {
public:
    static constexpr std::string_view kStageName = "$fieldPathQueryShape";
    static constexpr std::string_view kSingleFieldPath = "simpleField";
    static constexpr std::string_view kNestedFieldPath = "nested.Field.Path";

    FieldPathQueryShapeParseNode() : sdk::AggStageParseNode(kStageName) {}

    size_t getExpandedSize() const override {
        return 0;
    }

    std::vector<VariantNodeHandle> expand() const override {
        return {};
    }

    BSONObj getQueryShape(const sdk::QueryShapeOptsHandle& ctxHandle) const override {
        BSONObjBuilder builder;

        builder.append(kSingleFieldPath,
                       ctxHandle->serializeFieldPath(std::string(kSingleFieldPath)));
        builder.append(kNestedFieldPath,
                       ctxHandle->serializeFieldPath(std::string(kNestedFieldPath)));

        return BSON(kStageName << builder.obj());
    }

    std::unique_ptr<AggStageParseNode> clone() const override {
        return std::make_unique<FieldPathQueryShapeParseNode>();
    }

    static inline std::unique_ptr<sdk::AggStageParseNode> make() {
        return std::make_unique<FieldPathQueryShapeParseNode>();
    }

    static std::string applyHmacForTest(std::string_view sd) {
        return "REDACT_" + std::string{sd};
    }
};

TEST_F(AggStageTest, SerializingFieldPathQueryShapeSucceedsWithNoTransformation) {
    auto parseNode = new ExtensionAggStageParseNodeAdapter(FieldPathQueryShapeParseNode::make());
    auto handle = extension::AggStageParseNodeHandle{parseNode, kTestCapability};

    query_shape::SerializationOptions opts{};
    extension::host_connector::QueryShapeOptsAdapter adapter{&opts, getExpCtx(), kTestCapability};
    auto queryShape = handle->getQueryShape(adapter);

    ASSERT_BSONOBJ_EQ(BSON(FieldPathQueryShapeParseNode::kStageName
                           << BSON(FieldPathQueryShapeParseNode::kSingleFieldPath
                                   << FieldPathQueryShapeParseNode::kSingleFieldPath
                                   << FieldPathQueryShapeParseNode::kNestedFieldPath
                                   << FieldPathQueryShapeParseNode::kNestedFieldPath)),
                      queryShape);
}

TEST_F(AggStageTest, SerializingFieldPathQueryShapeSucceedsWithTransformation) {
    auto parseNode = new ExtensionAggStageParseNodeAdapter(FieldPathQueryShapeParseNode::make());
    auto handle = extension::AggStageParseNodeHandle{parseNode, kTestCapability};

    query_shape::SerializationOptions opts{};
    opts.transformIdentifiers = true;
    opts.transformIdentifiersCallback = FieldPathQueryShapeParseNode::applyHmacForTest;

    extension::host_connector::QueryShapeOptsAdapter adapter{&opts, getExpCtx(), kTestCapability};
    auto queryShape = handle->getQueryShape(adapter);

    auto transformedSingleField =
        opts.transformIdentifiersCallback(FieldPathQueryShapeParseNode::kSingleFieldPath);

    std::stringstream ss;
    ss << opts.transformIdentifiersCallback("nested") << "."
       << opts.transformIdentifiersCallback("Field") << "."
       << opts.transformIdentifiersCallback("Path");
    auto transformedNestedField = ss.str();

    ASSERT_BSONOBJ_EQ(
        BSON(FieldPathQueryShapeParseNode::kStageName
             << BSON(FieldPathQueryShapeParseNode::kSingleFieldPath
                     << transformedSingleField << FieldPathQueryShapeParseNode::kNestedFieldPath
                     << transformedNestedField)),
        queryShape);
}

class LiteralQueryShapeParseNode : public sdk::AggStageParseNode {
public:
    static constexpr std::string_view kStageName = "$literalQueryShape";
    static constexpr std::string_view kStringField = "str";
    static constexpr std::string_view kStringValue = "mongodb";
    static constexpr std::string_view kNumberField = "num";
    static constexpr int kNumberValue = 5;
    static constexpr std::string_view kObjectField = "obj";
    static const BSONObj kObjectValue;
    static constexpr std::string_view kDateField = "date";
    static const Date_t kDateValue;
    static constexpr std::string_view kRegexField = "regex";
    static const BSONRegEx kRegexValue;

    LiteralQueryShapeParseNode() : sdk::AggStageParseNode(kStageName) {}

    size_t getExpandedSize() const override {
        return 0;
    }

    std::vector<VariantNodeHandle> expand() const override {
        return {};
    }

    BSONObj getQueryShape(const sdk::QueryShapeOptsHandle& ctxHandle) const override {

        // Build a BSON object for the spec and keep the memory in scope across the calls to
        // serialize literal.
        BSONObjBuilder specBuilder;
        specBuilder.append(kStringField, kStringValue);
        specBuilder.append(kNumberField, kNumberValue);
        specBuilder.append(kObjectField, kObjectValue);
        specBuilder.append(kDateField, kDateValue);
        specBuilder.append(kRegexField, kRegexValue);
        auto spec = specBuilder.obj();

        // Build the query shape.
        BSONObjBuilder builder;
        ctxHandle->appendLiteral(builder, kStringField, spec[kStringField]);
        ctxHandle->appendLiteral(builder, kNumberField, spec[kNumberField]);
        ctxHandle->appendLiteral(builder, kObjectField, spec[kObjectField]);
        ctxHandle->appendLiteral(builder, kDateField, spec[kDateField]);
        ctxHandle->appendLiteral(builder, kRegexField, spec[kRegexField]);
        return BSON(kStageName << builder.obj());
    }

    std::unique_ptr<AggStageParseNode> clone() const override {
        return std::make_unique<LiteralQueryShapeParseNode>();
    }

    static inline std::unique_ptr<sdk::AggStageParseNode> make() {
        return std::make_unique<LiteralQueryShapeParseNode>();
    }

    static std::string applyHmacForTest(std::string_view sd) {
        return "REDACT_" + std::string{sd};
    }
};

inline const BSONObj LiteralQueryShapeParseNode::kObjectValue = BSON("hi" << "mongodb");
inline const Date_t LiteralQueryShapeParseNode::kDateValue = Date_t::fromMillisSinceEpoch(1000);
inline const BSONRegEx LiteralQueryShapeParseNode::kRegexValue = BSONRegEx("^mongo", "i");

TEST_F(AggStageTest, SerializingLiteralQueryShapeSucceedsWithNoTransformation) {
    auto parseNode = new ExtensionAggStageParseNodeAdapter(LiteralQueryShapeParseNode::make());
    auto handle = extension::AggStageParseNodeHandle{parseNode, kTestCapability};

    query_shape::SerializationOptions opts{};
    extension::host_connector::QueryShapeOptsAdapter adapter{&opts, getExpCtx(), kTestCapability};
    auto queryShape = handle->getQueryShape(adapter);

    BSONObjBuilder specBuilder;
    specBuilder.append(LiteralQueryShapeParseNode::kStringField,
                       LiteralQueryShapeParseNode::kStringValue);
    specBuilder.append(LiteralQueryShapeParseNode::kNumberField,
                       LiteralQueryShapeParseNode::kNumberValue);
    specBuilder.append(LiteralQueryShapeParseNode::kObjectField,
                       LiteralQueryShapeParseNode::kObjectValue);
    specBuilder.append(LiteralQueryShapeParseNode::kDateField,
                       LiteralQueryShapeParseNode::kDateValue);
    specBuilder.append(LiteralQueryShapeParseNode::kRegexField,
                       LiteralQueryShapeParseNode::kRegexValue);
    auto spec = specBuilder.obj();

    ASSERT_BSONOBJ_EQ(BSON(LiteralQueryShapeParseNode::kStageName << spec), queryShape);
}

TEST_F(AggStageTest, SerializingLiteralQueryShapeSucceedsWithDebugShape) {
    auto parseNode = new ExtensionAggStageParseNodeAdapter(LiteralQueryShapeParseNode::make());
    auto handle = extension::AggStageParseNodeHandle{parseNode, kTestCapability};

    query_shape::SerializationOptions opts =
        query_shape::SerializationOptions::kDebugQueryShapeSerializeOptions;
    extension::host_connector::QueryShapeOptsAdapter adapter{&opts, getExpCtx(), kTestCapability};
    auto queryShape = handle->getQueryShape(adapter);

    BSONObjBuilder specBuilder;
    specBuilder.append(LiteralQueryShapeParseNode::kStringField, "?string");
    specBuilder.append(LiteralQueryShapeParseNode::kNumberField, "?number");
    specBuilder.append(LiteralQueryShapeParseNode::kObjectField, "?object");
    specBuilder.append(LiteralQueryShapeParseNode::kDateField, "?date");
    specBuilder.append(LiteralQueryShapeParseNode::kRegexField, "?regex");
    auto spec = specBuilder.obj();

    ASSERT_BSONOBJ_EQ(BSON(LiteralQueryShapeParseNode::kStageName << spec), queryShape);
}

TEST_F(AggStageTest, SerializingLiteralQueryShapeSucceedsWithRepresentativeValues) {
    auto parseNode = new ExtensionAggStageParseNodeAdapter(LiteralQueryShapeParseNode::make());
    auto handle = extension::AggStageParseNodeHandle{parseNode, kTestCapability};

    query_shape::SerializationOptions opts =
        query_shape::SerializationOptions::kRepresentativeQueryShapeSerializeOptions;
    extension::host_connector::QueryShapeOptsAdapter adapter{&opts, getExpCtx(), kTestCapability};
    auto queryShape = handle->getQueryShape(adapter);

    BSONObjBuilder specBuilder;
    specBuilder.append(LiteralQueryShapeParseNode::kStringField, "?");
    specBuilder.append(LiteralQueryShapeParseNode::kNumberField, 1);
    specBuilder.append(LiteralQueryShapeParseNode::kObjectField, BSON("?" << "?"));
    specBuilder.append(LiteralQueryShapeParseNode::kDateField, Date_t::fromMillisSinceEpoch(0));
    specBuilder.append(LiteralQueryShapeParseNode::kRegexField, BSONRegEx("/?/"));
    auto spec = specBuilder.obj();

    ASSERT_BSONOBJ_EQ(BSON(LiteralQueryShapeParseNode::kStageName << spec), queryShape);
}

/**
 * Test class that tracks resource allocation and cleanup for lifecycle method testing.
 * open() allocates a resource, close() cleans it up, and reopen() reinitializes without cleanup.
 */
class ResourceTrackingExecAggStage : public ExecAggStageSource {
public:
    ResourceTrackingExecAggStage(std::string_view stageName) : ExecAggStageSource(stageName) {}

    ExtensionGetNextResult getNext(const QueryExecutionContextHandle& execCtx,
                                   MongoExtensionExecAggStage* execAggStage) override {
        return extension::ExtensionGetNextResult::eof();
    }

    void open() override {
        _resourceAllocated = true;
        _initialized = true;
    }

    void reopen() override {
        _initialized = true;
    }

    void close() override {
        _resourceAllocated = false;
        _initialized = false;
    }

    bool isResourceAllocated() const {
        return _resourceAllocated;
    }

    bool isInitialized() const {
        return _initialized;
    }

    BSONObj explain(const QueryExecutionContextHandle&,
                    ::MongoExtensionExplainVerbosity verbosity) const override {
        return BSONObj();
    }

    static inline std::unique_ptr<ExecAggStageBase> make() {
        return std::make_unique<ResourceTrackingExecAggStage>("$resourceTracking");
    }

private:
    bool _resourceAllocated = false;
    bool _initialized = false;
};

TEST_F(AggStageTest, ValidExecAggStageVTableGetNextSucceeds) {
    auto validExecAggStage = new extension::sdk::ExtensionExecAggStageAdapter(
        shared_test_stages::ValidExtensionExecAggStage::make());
    auto handle = extension::ExecAggStageHandle{validExecAggStage, kTestCapability};

    auto getNext = handle->getNext(_execCtx.get());
    ASSERT_EQUALS(extension::GetNextCode::kAdvanced, getNext.code);
    ASSERT_BSONOBJ_EQ(BSON("meow" << "adithi"), getNext.resultDocument->getUnownedBSONObj());

    getNext = handle->getNext(_execCtx.get());
    ASSERT_EQUALS(extension::GetNextCode::kPauseExecution, getNext.code);
    ASSERT_EQ(boost::none, getNext.resultDocument);

    getNext = handle->getNext(_execCtx.get());
    ASSERT_EQUALS(extension::GetNextCode::kAdvanced, getNext.code);
    ASSERT_BSONOBJ_EQ(BSON("meow" << "cedric"), getNext.resultDocument->getUnownedBSONObj());

    getNext = handle->getNext(_execCtx.get());
    ASSERT_EQUALS(extension::GetNextCode::kEOF, getNext.code);
    ASSERT_EQ(boost::none, getNext.resultDocument);
};

TEST_F(AggStageTest, ValidateStructStateAfterConvertingStructToGetNextResult) {
    ::MongoExtensionGetNextResult result = {.code =
                                                static_cast<::MongoExtensionGetNextResultCode>(10),
                                            .resultDocument = createEmptyByteContainer()};
    ASSERT_THROWS_WITH_CHECK(
        [&] {
            [[maybe_unused]] auto converted =
                extension::ExtensionGetNextResult::makeFromApiResult(result, kTestCapability);
        }(),
        AssertionException,
        [](const AssertionException& ex) {
            ASSERT_EQ(ex.code(), ErrorCodes::ExtensionError);
            ASSERT_STRING_CONTAINS(
                ex.reason(), str::stream() << "Invalid MongoExtensionGetNextResultCode: " << 10);
            assertionCount.tripwire.subtractAndFetch(1);
        });
    ASSERT_EQ(static_cast<::MongoExtensionGetNextResultCode>(10), result.code);
    ASSERT_EQ(::MongoExtensionByteContainerType::kByteView, result.resultDocument.type);
    ASSERT_EQ(nullptr, result.resultDocument.bytes.view.data);
    ASSERT_EQ(0, result.resultDocument.bytes.view.len);
}

class GetMetricsExtensionOperationMetrics : public OperationMetricsBase {
public:
    BSONObj serialize() const override {
        return BSON("counter" << _counter);
    }

    void update(MongoExtensionByteView) override {
        _counter++;
    }

private:
    int _counter = 0;
};

class GetMetricsExtensionExecAggStage
    : public extension::sdk::ExecAggStageSource,
      std::enable_shared_from_this<GetMetricsExtensionExecAggStage> {
public:
    GetMetricsExtensionExecAggStage(std::string stageName)
        : extension::sdk::ExecAggStageSource(stageName) {}

    extension::ExtensionGetNextResult getNext(
        const extension::sdk::QueryExecutionContextHandle& execCtx,
        MongoExtensionExecAggStage* execAggStage) override {
        auto metrics = execCtx->getMetrics(execAggStage);
        metrics->update(MongoExtensionByteView{nullptr, 0});

        auto metricsBson = metrics->serialize();
        auto counterVal = metricsBson["counter"].Int();
        if (counterVal == 1) {
            return extension::ExtensionGetNextResult::advanced(
                makeExtensionBSONObjAsByteBuf(BSON("hi" << "finley")));
        } else if (counterVal == 2) {
            return extension::ExtensionGetNextResult::eof();
        }

        tasserted(11213508, "counterVal can only be 1 or 2 at this point");
    }

    std::unique_ptr<OperationMetricsBase> createMetrics() const override {
        return std::make_unique<GetMetricsExtensionOperationMetrics>();
    }

    void open() override {}

    void reopen() override {}

    void close() override {}

    BSONObj explain(const QueryExecutionContextHandle&,
                    ::MongoExtensionExplainVerbosity verbosity) const override {
        return BSONObj();
    }

    static inline std::unique_ptr<ExecAggStageBase> make() {
        return std::make_unique<GetMetricsExtensionExecAggStage>("$getMetrics");
    }
};

TEST_F(AggStageTest, GetMetricsExtensionExecAggStageSucceeds) {
    QueryTestServiceContext testCtx;
    auto opCtx = testCtx.makeOperationContext();

    auto getMetricsExecAggStage =
        new extension::sdk::ExtensionExecAggStageAdapter(GetMetricsExtensionExecAggStage::make());
    auto handle = ExecAggStageHandle{getMetricsExecAggStage, kTestCapability};

    // Create a test expression context that can be wrapped by QueryExecutionContextAdapter.
    auto expCtx = make_intrusive<ExpressionContextForTest>(
        opCtx.get(),
        NamespaceString::createNamespaceString_forTest("test"sv, "namespace"sv),
        SerializationContext());
    std::unique_ptr<host::QueryExecutionContext> wrappedCtx =
        std::make_unique<host::QueryExecutionContext>(expCtx.get());
    host_connector::QueryExecutionContextAdapter adapter(std::move(wrappedCtx), kTestCapability);

    // Call getNext which triggers the getMetrics call logic.
    auto getNext = handle->getNext(&adapter);
    ASSERT_EQUALS(extension::GetNextCode::kAdvanced,
                  getNext.code);  // should return Advanced, since the metrics counter should be 1.

    // Call getNext again, which should build on the existing metrics from the last call.
    getNext = handle->getNext(&adapter);
    ASSERT_EQUALS(extension::GetNextCode::kEOF,
                  getNext.code);  // should return EOF, since the metrics counter should be 2.

    // Now switch out the OpCtx and make sure that the metrics also get reset.
    QueryTestServiceContext newTestCtx;
    auto newOpCtx = newTestCtx.makeOperationContext();
    expCtx->setOperationContext(newOpCtx.get());

    // Call getNext which triggers the getMetrics call logic.
    getNext = handle->getNext(&adapter);
    ASSERT_EQUALS(extension::GetNextCode::kAdvanced,
                  getNext.code);  // should return Advanced, since the metrics counter should be 1.
}

TEST_F(AggStageTest, TestValidExecAggStageFromCompiledLogicalAggStage) {
    auto logicalStage = new extension::sdk::ExtensionLogicalAggStageAdapter(
        shared_test_stages::TestLogicalStageCompile::make());
    auto handle = extension::LogicalAggStageHandle{logicalStage, kTestCapability};

    auto compiledExecAggStageHandle = handle->compile();

    // Test getNext() on compiled ExecAggStage from LogicalStage.
    {
        auto getNext = compiledExecAggStageHandle->getNext(_execCtx.get());
        ASSERT_EQUALS(extension::GetNextCode::kAdvanced, getNext.code);
        ASSERT_BSONOBJ_EQ(BSON("meow" << "adithi"), getNext.resultDocument->getUnownedBSONObj());
        ASSERT_BSONOBJ_EQ(BSON("$searchScore" << 1.0), getNext.resultMetadata->getUnownedBSONObj());
    }

    {
        auto getNext = compiledExecAggStageHandle->getNext(_execCtx.get());
        ASSERT_EQUALS(extension::GetNextCode::kPauseExecution, getNext.code);
        ASSERT_EQ(boost::none, getNext.resultDocument);
        ASSERT_EQ(boost::none, getNext.resultMetadata);
    }

    {
        auto getNext = compiledExecAggStageHandle->getNext(_execCtx.get());
        ASSERT_EQUALS(extension::GetNextCode::kAdvanced, getNext.code);
        ASSERT_BSONOBJ_EQ(BSON("meow" << "cedric"), getNext.resultDocument->getUnownedBSONObj());
        ASSERT_BSONOBJ_EQ(BSON("$textScore" << 2.0), getNext.resultMetadata->getUnownedBSONObj());
    }

    {
        auto getNext = compiledExecAggStageHandle->getNext(_execCtx.get());
        ASSERT_EQUALS(extension::GetNextCode::kEOF, getNext.code);
        ASSERT_EQ(boost::none, getNext.resultDocument);
        ASSERT_EQ(boost::none, getNext.resultMetadata);
    }
}

TEST_F(AggStageTest, TestValidExecAggStageFromCompiledSourceLogicalAggStage) {
    auto logicalStage = new extension::sdk::ExtensionLogicalAggStageAdapter(
        std::make_unique<shared_test_stages::FruitsAsDocumentsLogicalStage>(
            shared_test_stages::kFruitsAsDocumentsName, BSONObj()));
    auto handle = extension::LogicalAggStageHandle{logicalStage, kTestCapability};

    auto compiledExecAggStageHandle = handle->compile();

    // Test getNext() on compiled ExecAggStage from LogicalStage.
    {
        auto getNext = compiledExecAggStageHandle->getNext(_execCtx.get());
        ASSERT_EQUALS(extension::GetNextCode::kAdvanced, getNext.code);
        ASSERT_BSONOBJ_EQ(BSON("_id" << 1 << "apples" << "red"),
                          getNext.resultDocument->getUnownedBSONObj());
    }

    {
        auto getNext = compiledExecAggStageHandle->getNext(_execCtx.get());
        ASSERT_EQUALS(extension::GetNextCode::kAdvanced, getNext.code);
        ASSERT_BSONOBJ_EQ(BSON("_id" << 2 << "oranges" << 5),
                          getNext.resultDocument->getUnownedBSONObj());
    }

    {
        auto getNext = compiledExecAggStageHandle->getNext(_execCtx.get());
        ASSERT_EQUALS(extension::GetNextCode::kAdvanced, getNext.code);
        ASSERT_BSONOBJ_EQ(BSON("_id" << 3 << "bananas" << false),
                          getNext.resultDocument->getUnownedBSONObj());
    }

    {
        auto getNext = compiledExecAggStageHandle->getNext(_execCtx.get());
        ASSERT_EQUALS(extension::GetNextCode::kAdvanced, getNext.code);
        ASSERT_BSONOBJ_EQ(
            BSON("_id" << 4 << "tropical fruits" << BSON_ARRAY("rambutan" << "durian" << "lychee")),
            getNext.resultDocument->getUnownedBSONObj());
    }

    {
        auto getNext = compiledExecAggStageHandle->getNext(_execCtx.get());
        ASSERT_EQUALS(extension::GetNextCode::kAdvanced, getNext.code);
        ASSERT_BSONOBJ_EQ(BSON("_id" << 5 << "pie" << 3.14159),
                          getNext.resultDocument->getUnownedBSONObj());
    }

    {
        auto getNext = compiledExecAggStageHandle->getNext(_execCtx.get());
        ASSERT_EQUALS(extension::GetNextCode::kEOF, getNext.code);
        ASSERT_EQ(boost::none, getNext.resultDocument);
    }
}

TEST_F(AggStageTest, ValidateExecAggStageLifecycleFunctions) {
    auto trackingExecAggStageImpl = ResourceTrackingExecAggStage::make();
    auto* trackingExecAggStageImplPtr =
        static_cast<ResourceTrackingExecAggStage*>(trackingExecAggStageImpl.get());
    auto trackingExecAggStage =
        new extension::sdk::ExtensionExecAggStageAdapter(std::move(trackingExecAggStageImpl));
    auto handle = ExecAggStageHandle{trackingExecAggStage, kTestCapability};

    // Open allocates resources.
    handle->open();
    ASSERT_TRUE(trackingExecAggStageImplPtr->isResourceAllocated());
    ASSERT_TRUE(trackingExecAggStageImplPtr->isInitialized());

    // Reopen reinitializes the stage without cleaning up resources.
    handle->reopen();
    ASSERT_TRUE(trackingExecAggStageImplPtr->isResourceAllocated());
    ASSERT_TRUE(trackingExecAggStageImplPtr->isInitialized());

    // Close cleans up all resources.
    handle->close();
    ASSERT_FALSE(trackingExecAggStageImplPtr->isResourceAllocated());
    ASSERT_FALSE(trackingExecAggStageImplPtr->isInitialized());
}

TEST_F(AggStageTest, TestDPLRaiiVecToAbiArrayRoundTrip) {
    shared_test_stages::CountingLogicalStage::alive = 0;
    shared_test_stages::CountingParse::alive = 0;

    auto logicalStage =
        new sdk::ExtensionLogicalAggStageAdapter(shared_test_stages::CountingLogicalStage::make());
    auto parseNode =
        new sdk::ExtensionAggStageParseNodeAdapter(shared_test_stages::CountingParse::make());

    ASSERT_EQ(shared_test_stages::CountingLogicalStage::alive, 1);
    ASSERT_EQ(shared_test_stages::CountingParse::alive, 1);

    // Convert vector of RAII handles to an ABI array.
    std::vector<extension::VariantDPLHandle> originalVector;
    originalVector.emplace_back(extension::LogicalAggStageHandle{logicalStage, kTestCapability});
    originalVector.emplace_back(extension::AggStageParseNodeHandle{parseNode, kTestCapability});

    std::vector<::MongoExtensionDPLArrayElement> abiArray{originalVector.size()};
    ::MongoExtensionDPLArray abiArr{originalVector.size(), abiArray.data()};

    sdk::raiiVectorToAbiArray(std::move(originalVector), abiArr);

    // Verify ABI array is correctly populated.
    ASSERT_EQ(abiArray[0].type, ::MongoExtensionDPLArrayElementType::kLogical);
    ASSERT_NE(abiArray[0].element.logicalStage, nullptr);

    ASSERT_EQ(abiArray[1].type, ::MongoExtensionDPLArrayElementType::kParse);
    ASSERT_NE(abiArray[1].element.parseNode, nullptr);

    // Convert ABI array to vector of RAII handles (round-trip)
    auto roundTripVector = extension::dplArrayToRaiiVector(abiArr, kTestCapability);

    // Verify handle vector is correctly populated.
    ASSERT_EQ(roundTripVector.size(), 2U);

    ASSERT_TRUE(std::holds_alternative<extension::LogicalAggStageHandle>(roundTripVector[0]));
    auto& logicalHandle = std::get<extension::LogicalAggStageHandle>(roundTripVector[0]);
    ASSERT_EQ(logicalHandle.get(), logicalStage);

    ASSERT_TRUE(std::holds_alternative<extension::AggStageParseNodeHandle>(roundTripVector[1]));
    auto& parseHandle = std::get<extension::AggStageParseNodeHandle>(roundTripVector[1]);
    ASSERT_EQ(parseHandle.get(), parseNode);

    // Verify that the ABI array elements' ownership has been transferred, but the instances are
    // still alive.
    ASSERT_EQ(abiArray[0].element.logicalStage, nullptr);
    ASSERT_EQ(abiArray[1].element.parseNode, nullptr);
    ASSERT_EQ(shared_test_stages::CountingLogicalStage::alive, 1);
    ASSERT_EQ(shared_test_stages::CountingParse::alive, 1);
}

TEST_F(AggStageTest, TestDPLRaiiVecToAbiArrayWithFailPoint) {
    shared_test_stages::CountingLogicalStage::alive = 0;
    shared_test_stages::CountingParse::alive = 0;

    auto logicalStage =
        new sdk::ExtensionLogicalAggStageAdapter(shared_test_stages::CountingLogicalStage::make());
    auto parseNode =
        new sdk::ExtensionAggStageParseNodeAdapter(shared_test_stages::CountingParse::make());

    ASSERT_EQ(shared_test_stages::CountingLogicalStage::alive, 1);
    ASSERT_EQ(shared_test_stages::CountingParse::alive, 1);

    std::vector<extension::VariantDPLHandle> dplVec;
    dplVec.emplace_back(extension::LogicalAggStageHandle{logicalStage, kTestCapability});
    dplVec.emplace_back(extension::AggStageParseNodeHandle{parseNode, kTestCapability});

    std::vector<::MongoExtensionDPLArrayElement> abiArray{dplVec.size()};
    ::MongoExtensionDPLArray abiArr{dplVec.size(), abiArray.data()};

    // Enable the fail point to test error handling.
    auto failDPLConversion = globalFailPointRegistry().find("failVariantDPLConversion");
    failDPLConversion->setMode(FailPoint::skip, 1);

    ASSERT_THROWS_CODE(
        [&] {
            extension::sdk::raiiVectorToAbiArray(std::move(dplVec), abiArr);
        }(),
        DBException,
        11365501);

    failDPLConversion->setMode(FailPoint::off, 0);

    // Verify all instances are destroyed even after exception.
    ASSERT_EQ(shared_test_stages::CountingLogicalStage::alive, 0);
    ASSERT_EQ(shared_test_stages::CountingParse::alive, 0);
}

TEST_F(AggStageTest, TestDPLArrayContainerRoundTrip) {
    shared_test_stages::CountingLogicalStage::alive = 0;
    shared_test_stages::CountingParse::alive = 0;

    auto logicalStage =
        new sdk::ExtensionLogicalAggStageAdapter(shared_test_stages::CountingLogicalStage::make());
    auto parseNode =
        new sdk::ExtensionAggStageParseNodeAdapter(shared_test_stages::CountingParse::make());

    ASSERT_EQ(shared_test_stages::CountingLogicalStage::alive, 1);
    ASSERT_EQ(shared_test_stages::CountingParse::alive, 1);

    std::vector<extension::VariantDPLHandle> sdkElements;
    sdkElements.emplace_back(extension::LogicalAggStageHandle{logicalStage, kTestCapability});
    sdkElements.emplace_back(extension::AggStageParseNodeHandle{parseNode, kTestCapability});

    auto sdkAdapter = std::make_unique<sdk::ExtensionDPLArrayContainerAdapter>(
        sdk::DPLArrayContainer(std::move(sdkElements)));

    DPLArrayContainerHandle arrayContainer(sdkAdapter.release(), kTestCapability);
    ASSERT_EQ(arrayContainer->size(), 2U);

    // Transfer the elements to a vector of RAII handles.
    auto roundTripVector = arrayContainer->transfer();
    ASSERT_EQ(roundTripVector.size(), 2U);
    ASSERT_TRUE(std::holds_alternative<extension::LogicalAggStageHandle>(roundTripVector[0]));
    ASSERT_TRUE(std::holds_alternative<extension::AggStageParseNodeHandle>(roundTripVector[1]));

    ASSERT_EQ(shared_test_stages::CountingLogicalStage::alive, 1);
    ASSERT_EQ(shared_test_stages::CountingParse::alive, 1);
}

/**
 * A parse node whose vtable is missing every entry except 'destroy'. It stands in for an extension
 * that hands back a node which fails the host's vtable check, while still being destroyable.
 */
class BadVTableParseNode : public ::MongoExtensionAggStageParseNode {
public:
    static inline int alive = 0;

    BadVTableParseNode() : ::MongoExtensionAggStageParseNode{&kVTable} {
        ++alive;
    }

    ~BadVTableParseNode() {
        --alive;
    }

private:
    static void _destroy(::MongoExtensionAggStageParseNode* parseNode) {
        delete static_cast<BadVTableParseNode*>(parseNode);
    }

    static const ::MongoExtensionAggStageParseNodeVTable kVTable;
};

const ::MongoExtensionAggStageParseNodeVTable BadVTableParseNode::kVTable{
    .destroy = &BadVTableParseNode::_destroy};

TEST_F(AggStageTest, ExpandedArrayTransferDestroysElementsExactlyOnceOnInvalidVTable) {
    BadVTableParseNode::alive = 0;
    shared_test_stages::CountingParse::alive = 0;

    std::vector<::MongoExtensionExpandedArrayElement> abiArray{2};
    abiArray[0].type = ::MongoExtensionAggStageNodeType::kParseNode;
    abiArray[0].parseOrAst.parse = new BadVTableParseNode();
    abiArray[1].type = ::MongoExtensionAggStageNodeType::kParseNode;
    abiArray[1].parseOrAst.parse =
        new sdk::ExtensionAggStageParseNodeAdapter(shared_test_stages::CountingParse::make());

    ASSERT_EQ(BadVTableParseNode::alive, 1);
    ASSERT_EQ(shared_test_stages::CountingParse::alive, 1);

    ::MongoExtensionExpandedArray abiArr{abiArray.size(), abiArray.data()};

    // The handle adopts the element before the vtable is validated, so the bad element is destroyed
    // by the handle while unwinding. Its array slot must already be null by then, otherwise the
    // scope guard in abiArrayToRaiiVector() destroys it a second time.
    ASSERT_TASSERT_CODE(extension::expandedArrayToRaiiVector(abiArr, kTestCapability),
                        ErrorCodes::InvalidExtensionVTable);

    // Both elements are destroyed exactly once: 'alive' would go negative on a double destroy.
    ASSERT_EQ(BadVTableParseNode::alive, 0);
    ASSERT_EQ(shared_test_stages::CountingParse::alive, 0);
    ASSERT_EQ(abiArray[0].parseOrAst.parse, nullptr);
    ASSERT_EQ(abiArray[1].parseOrAst.parse, nullptr);
}

TEST_F(AggStageTest, DPLArrayTransferDestroysElementsExactlyOnceOnInvalidVTable) {
    BadVTableParseNode::alive = 0;
    shared_test_stages::CountingLogicalStage::alive = 0;

    std::vector<::MongoExtensionDPLArrayElement> abiArray{2};
    abiArray[0].type = ::MongoExtensionDPLArrayElementType::kParse;
    abiArray[0].element.parseNode = new BadVTableParseNode();
    abiArray[1].type = ::MongoExtensionDPLArrayElementType::kLogical;
    abiArray[1].element.logicalStage =
        new sdk::ExtensionLogicalAggStageAdapter(shared_test_stages::CountingLogicalStage::make());

    ASSERT_EQ(BadVTableParseNode::alive, 1);
    ASSERT_EQ(shared_test_stages::CountingLogicalStage::alive, 1);

    ::MongoExtensionDPLArray abiArr{abiArray.size(), abiArray.data()};

    ASSERT_TASSERT_CODE(extension::dplArrayToRaiiVector(abiArr, kTestCapability),
                        ErrorCodes::InvalidExtensionVTable);

    ASSERT_EQ(BadVTableParseNode::alive, 0);
    ASSERT_EQ(shared_test_stages::CountingLogicalStage::alive, 0);
    ASSERT_EQ(abiArray[0].element.parseNode, nullptr);
    ASSERT_EQ(abiArray[1].element.logicalStage, nullptr);
}

sdk::DistributedPlanLogic makeTestDistributedPlanLogic() {
    sdk::DistributedPlanLogic dpl;

    auto makeCountingLogicalStage = [] {
        return extension::LogicalAggStageHandle{
            new sdk::ExtensionLogicalAggStageAdapter(
                shared_test_stages::CountingLogicalStage::make()),
            SdkTest::kTestCapability};
    };

    {
        std::vector<extension::VariantDPLHandle> elements;
        elements.emplace_back(makeCountingLogicalStage());
        dpl.mergingPipeline = sdk::DPLArrayContainer(std::move(elements));
    }

    {
        std::vector<extension::VariantDPLHandle> elements;
        elements.emplace_back(makeCountingLogicalStage());
        elements.emplace_back(makeCountingLogicalStage());
        dpl.shardsPipeline = sdk::DPLArrayContainer(std::move(elements));
    }

    dpl.sortPattern = BSON("_id" << 1);

    return dpl;
}

TEST_F(AggStageTest, TestDPLWithCountingStages) {
    shared_test_stages::CountingLogicalStage::alive = 0;

    auto handle = DistributedPlanLogicHandle(
        new sdk::ExtensionDistributedPlanLogicAdapter(makeTestDistributedPlanLogic()),
        kTestCapability);

    // Three counting stages are created for the DPL object.
    ASSERT_EQ(shared_test_stages::CountingLogicalStage::alive, 3);

    // Confirm extractShardsPipeline() returns a vector with 2 logical stages.
    {
        auto shardsPipeline = handle->extractShardsPipeline();
        ASSERT_EQ(shardsPipeline.size(), 2U);
        ASSERT_TRUE(std::holds_alternative<LogicalAggStageHandle>(shardsPipeline[0]));
        ASSERT_TRUE(std::holds_alternative<LogicalAggStageHandle>(shardsPipeline[1]));

        // All three counting stages should still be alive.
        ASSERT_EQ(shared_test_stages::CountingLogicalStage::alive, 3);
    }

    // 2 stages are destroyed when shardsPipeline goes out of scope.
    ASSERT_EQ(shared_test_stages::CountingLogicalStage::alive, 1);

    // Confirm extractMergingPipeline() returns a vector with 1 logical stage.
    {
        auto mergingPipeline = handle->extractMergingPipeline();
        ASSERT_EQ(mergingPipeline.size(), 1U);
        ASSERT_TRUE(std::holds_alternative<LogicalAggStageHandle>(mergingPipeline[0]));

        ASSERT_EQ(shared_test_stages::CountingLogicalStage::alive, 1);
    }

    // Stages are destroyed when mergingPipeline goes out of scope.
    ASSERT_EQ(shared_test_stages::CountingLogicalStage::alive, 0);

    // Confirm getSortPattern() returns the appropriate sort pattern.
    {
        auto sortPattern = handle->getSortPattern();
        ASSERT_BSONOBJ_EQ(BSON("_id" << 1), sortPattern);
    }
}

TEST_F(AggStageTest, TestEmptyDistributedPlanLogic) {
    auto handle = DistributedPlanLogicHandle(
        new sdk::ExtensionDistributedPlanLogicAdapter(sdk::DistributedPlanLogic{}),
        kTestCapability);

    // Verify that extractShardsPipeline() returns an empty vector when the C returns nullptr.
    {
        auto shardsPipeline = handle->extractShardsPipeline();
        ASSERT_EQ(shardsPipeline.size(), 0U);
    }

    // Verify that extractMergingPipeline() returns an empty vector when the C API returns nullptr.
    {
        auto mergingPipeline = handle->extractMergingPipeline();
        ASSERT_EQ(mergingPipeline.size(), 0U);
    }

    // Verify that getSortPattern() returns an empty BSONObj.
    {
        auto sortPattern = handle->getSortPattern();
        ASSERT_BSONOBJ_EQ(BSONObj(), sortPattern);
    }
}

/**
 * MergeOnlyLogicalStage must always run on the merge pipeline. It cannot run on shards.
 */
class MergeOnlyLogicalStage : public shared_test_stages::TransformLogicalAggStage {
public:
    boost::optional<sdk::DistributedPlanLogic> getDistributedPlanLogic() const override {
        sdk::DistributedPlanLogic dpl;

        {
            std::vector<extension::VariantDPLHandle> elements;
            elements.emplace_back(extension::LogicalAggStageHandle{
                new sdk::ExtensionLogicalAggStageAdapter(std::make_unique<MergeOnlyLogicalStage>()),
                SdkTest::kTestCapability});
            dpl.mergingPipeline = sdk::DPLArrayContainer(std::move(elements));
        }

        return dpl;
    }
};

TEST_F(AggStageTest, TestMergeOnlyDistributedPlanLogic) {
    auto logicalStageHandle = LogicalAggStageHandle(
        new sdk::ExtensionLogicalAggStageAdapter(std::make_unique<MergeOnlyLogicalStage>()),
        kTestCapability);

    auto dpl = logicalStageHandle->getDistributedPlanLogic();
    // Confirm that the dpl is valid; it must run on the merge pipeline.
    ASSERT_TRUE(dpl.isValid());

    // Verify shards pipeline is empty; it cannot fully run on shards.
    auto shardsPipeline = dpl->extractShardsPipeline();
    ASSERT_EQ(shardsPipeline.size(), 0U);

    // Verify merging pipeline has one MergeOnlyLogicalStage.
    auto mergingPipeline = dpl->extractMergingPipeline();
    ASSERT_EQ(mergingPipeline.size(), 1U);
    ASSERT_TRUE(std::holds_alternative<LogicalAggStageHandle>(mergingPipeline[0]));
}

// Test fixture for extension parse nodes that implement clone().
class CloneableExtensionParseNode : public sdk::AggStageParseNode {
public:
    explicit CloneableExtensionParseNode(BSONObj spec)
        : sdk::AggStageParseNode("$cloneable"), _spec(spec) {}

    size_t getExpandedSize() const override {
        MONGO_UNIMPLEMENTED;
    }

    std::vector<VariantNodeHandle> expand() const override {
        MONGO_UNIMPLEMENTED;
    }

    BSONObj getQueryShape(const sdk::QueryShapeOptsHandle&) const override {
        return _spec;
    }

    BSONObj toBsonForLog() const override {
        return BSON(_name << _spec);
    }

    std::unique_ptr<sdk::AggStageParseNode> clone() const override {
        return std::make_unique<CloneableExtensionParseNode>(_spec);
    }

    BSONObj getSpec() const {
        return _spec;
    }

    static inline std::unique_ptr<sdk::AggStageParseNode> make(BSONObj spec) {
        return std::make_unique<CloneableExtensionParseNode>(spec);
    }

private:
    BSONObj _spec;
};

using HostParseNodeCloneTest = AggStageTest;

TEST_F(HostParseNodeCloneTest, CloneExtensionAllocatedParseNodePreservesName) {
    auto spec = BSON("field" << "value");

    auto extensionParseNode =
        new sdk::ExtensionAggStageParseNodeAdapter(CloneableExtensionParseNode::make(spec));
    auto handle = AggStageParseNodeHandle{extensionParseNode, kTestCapability};

    // Clone the parse node.
    auto clonedHandle = handle->clone();

    // Verify the clone is extension-allocated (not host-allocated).
    ASSERT_FALSE(host::HostAggStageParseNodeAdapter::isHostAllocated(*clonedHandle.get()));

    // Verify the clone has the same name.
    ASSERT_EQ(handle->getName(), clonedHandle->getName());
}

TEST_F(HostParseNodeCloneTest, CloneExtensionAllocatedParseNodeIsIndependent) {
    auto spec = BSON("data" << 42);

    auto extensionParseNode =
        new sdk::ExtensionAggStageParseNodeAdapter(CloneableExtensionParseNode::make(spec));
    auto handle = AggStageParseNodeHandle{extensionParseNode, kTestCapability};

    // Clone the parse node.
    auto clonedHandle = handle->clone();

    // Verify they are different objects.
    ASSERT_NE(handle.get(), clonedHandle.get());

    // Both should still be valid.
    ASSERT_TRUE(handle.isValid());
    ASSERT_TRUE(clonedHandle.isValid());
}

TEST_F(HostParseNodeCloneTest, CloneExtensionAllocatedParseNodePreservesQueryShape) {
    auto spec = BSON("field" << "value"
                             << "count" << 42);

    auto extensionParseNode =
        new sdk::ExtensionAggStageParseNodeAdapter(CloneableExtensionParseNode::make(spec));
    auto handle = AggStageParseNodeHandle{extensionParseNode, kTestCapability};

    // Clone the parse node.
    auto clonedHandle = handle->clone();

    // Verify query shape is preserved (CloneableExtensionParseNode returns _spec as query shape).
    query_shape::SerializationOptions opts{};
    extension::host_connector::QueryShapeOptsAdapter adapter{&opts, getExpCtx(), kTestCapability};
    ASSERT_BSONOBJ_EQ(handle->getQueryShape(adapter), clonedHandle->getQueryShape(adapter));
}

// Test fixture for extension parse nodes that implement both clone() and expand().
class ExpandableCloneableExtensionParseNode : public sdk::AggStageParseNode {
public:
    explicit ExpandableCloneableExtensionParseNode(BSONObj spec)
        : sdk::AggStageParseNode("$expandableCloneable"), _spec(spec) {}

    size_t getExpandedSize() const override {
        return 1;
    }

    std::vector<VariantNodeHandle> expand() const override {
        std::vector<VariantNodeHandle> expanded;
        expanded.reserve(1);
        // Expand to a simple NoOp extension parse node.
        expanded.emplace_back(sdk::makeNegotiatedHandle<AggStageParseNodeHandle>(
            new sdk::ExtensionAggStageParseNodeAdapter(
                shared_test_stages::DesugarToEmptyParseNode::make())));
        return expanded;
    }

    BSONObj getQueryShape(const sdk::QueryShapeOptsHandle&) const override {
        return _spec;
    }

    BSONObj toBsonForLog() const override {
        return BSON(_name << _spec);
    }

    std::unique_ptr<sdk::AggStageParseNode> clone() const override {
        return std::make_unique<ExpandableCloneableExtensionParseNode>(_spec);
    }

    static inline std::unique_ptr<sdk::AggStageParseNode> make(BSONObj spec) {
        return std::make_unique<ExpandableCloneableExtensionParseNode>(spec);
    }

private:
    BSONObj _spec;
};

TEST_F(HostParseNodeCloneTest, ClonedParseNodeQueryShapeUnaffectedByExpandOnOther) {
    auto spec = BSON("field" << "value"
                             << "count" << 42);

    auto extensionParseNode = new sdk::ExtensionAggStageParseNodeAdapter(
        ExpandableCloneableExtensionParseNode::make(spec));
    auto handle = AggStageParseNodeHandle{extensionParseNode, kTestCapability};

    // Clone the parse node.
    auto clonedHandle = handle->clone();

    // Get query shape before expand.
    query_shape::SerializationOptions opts{};
    extension::host_connector::QueryShapeOptsAdapter adapter{&opts, getExpCtx(), kTestCapability};
    auto originalQueryShape = handle->getQueryShape(adapter);
    auto clonedQueryShape = clonedHandle->getQueryShape(adapter);
    ASSERT_BSONOBJ_EQ(originalQueryShape, clonedQueryShape);

    // Expand the original handle (not the clone).
    auto expanded = handle->expand();
    ASSERT_EQ(expanded.size(), 1);

    // Verify the cloned handle still returns the same query shape after the original was expanded.
    ASSERT_BSONOBJ_EQ(clonedQueryShape, clonedHandle->getQueryShape(adapter));
}

// Test fixture for extension AST nodes that implement clone().
class CloneableExtensionAstNode : public sdk::AggStageAstNode {
public:
    explicit CloneableExtensionAstNode(BSONObj properties)
        : sdk::AggStageAstNode("$cloneableAst"), _properties(properties.getOwned()) {}

    BSONObj getProperties() const override {
        return _properties;
    }

    std::unique_ptr<sdk::LogicalAggStage> promote(
        const ::MongoExtensionCatalogContext& catalogContext) const override{MONGO_UNIMPLEMENTED}

    std::unique_ptr<sdk::AggStageAstNode> clone() const override {
        return std::make_unique<CloneableExtensionAstNode>(_properties);
    }

    static inline std::unique_ptr<sdk::AggStageAstNode> make(BSONObj properties) {
        return std::make_unique<CloneableExtensionAstNode>(properties);
    }

private:
    BSONObj _properties;
};

using HostAstNodeCloneTest = AggStageTest;

TEST_F(HostAstNodeCloneTest, CloneExtensionAllocatedAstNodePreservesName) {
    auto properties = BSON("needsMerge" << true);

    auto extensionAstNode =
        new sdk::ExtensionAggStageAstNodeAdapter(CloneableExtensionAstNode::make(properties));
    auto handle = AggStageAstNodeHandle{extensionAstNode, kTestCapability};

    // Clone the AST node.
    auto clonedHandle = handle->clone();

    // Verify the clone is extension-allocated (not host-allocated).
    ASSERT_FALSE(host::HostAggStageAstNodeAdapter::isHostAllocated(*clonedHandle.get()));

    // Verify the clone has the same name.
    ASSERT_EQ(handle->getName(), clonedHandle->getName());
}

TEST_F(HostAstNodeCloneTest, CloneExtensionAllocatedAstNodeIsIndependent) {
    auto properties = BSON("streamable" << false);

    auto extensionAstNode =
        new sdk::ExtensionAggStageAstNodeAdapter(CloneableExtensionAstNode::make(properties));
    auto handle = AggStageAstNodeHandle{extensionAstNode, kTestCapability};

    // Clone the AST node.
    auto clonedHandle = handle->clone();

    // Verify they are different objects.
    ASSERT_NE(handle.get(), clonedHandle.get());

    // Both should still be valid.
    ASSERT_TRUE(handle.isValid());
    ASSERT_TRUE(clonedHandle.isValid());
}

TEST_F(HostAstNodeCloneTest, CloneExtensionAllocatedAstNodePreservesProperties) {
    auto properties = BSON("position" << "first");

    auto extensionAstNode =
        new sdk::ExtensionAggStageAstNodeAdapter(CloneableExtensionAstNode::make(properties));
    auto handle = AggStageAstNodeHandle{extensionAstNode, kTestCapability};

    // Clone the AST node.
    auto clonedHandle = handle->clone();

    // Verify properties are preserved. Note: getProperties() returns a
    // MongoExtensionStaticProperties which parses the BSON into a structured object.
    auto originalProps = handle->getProperties();
    auto clonedProps = clonedHandle->getProperties();

    // Both should have same position property.
    ASSERT_EQ(originalProps.getPosition(), clonedProps.getPosition());
}

class ConfigurableViewPolicyExtensionAstNode : public sdk::AggStageAstNode {
public:
    ConfigurableViewPolicyExtensionAstNode(MongoExtensionFirstStageViewApplicationPolicy viewPolicy)
        : sdk::AggStageAstNode("$configurableViewPolicy"), _viewPolicy(viewPolicy) {}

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

    static inline std::unique_ptr<sdk::AggStageAstNode> make(
        MongoExtensionFirstStageViewApplicationPolicy viewPolicy) {
        return std::make_unique<ConfigurableViewPolicyExtensionAstNode>(viewPolicy);
    }

private:
    MongoExtensionFirstStageViewApplicationPolicy _viewPolicy;
};

class ResolvedNamespaceBindingExtensionAstNode : public sdk::AggStageAstNode {
public:
    ResolvedNamespaceBindingExtensionAstNode() : sdk::AggStageAstNode("$viewInfoBinding") {}

    std::unique_ptr<sdk::LogicalAggStage> promote(
        const ::MongoExtensionCatalogContext& catalogContext) const override {
        MONGO_UNIMPLEMENTED;
    }

    std::unique_ptr<sdk::AggStageAstNode> clone() const override {
        MONGO_UNIMPLEMENTED;
    }

    void bindResolvedNamespace(const ResolvedNamespace& resolvedNamespace) override {
        _boundDbName = std::string(resolvedNamespace.dbName());
        _boundViewName = std::string(resolvedNamespace.viewName());
        _boundPipeline = resolvedNamespace.viewPipeline();
    }

    std::string_view getBoundDbName() const {
        return _boundDbName;
    }

    std::string_view getBoundViewName() const {
        return _boundViewName;
    }

    const std::vector<BSONObj>& getBoundPipeline() const {
        return _boundPipeline;
    }

    static inline std::unique_ptr<sdk::AggStageAstNode> make() {
        return std::make_unique<ResolvedNamespaceBindingExtensionAstNode>();
    }

private:
    std::string _boundDbName;
    std::string _boundViewName;
    std::vector<BSONObj> _boundPipeline;
};

TEST_F(AggStageTest, ExtensionAstNodeCanReturnDefaultViewPolicy) {
    auto extensionAstNode =
        new sdk::ExtensionAggStageAstNodeAdapter(ConfigurableViewPolicyExtensionAstNode::make(
            MongoExtensionFirstStageViewApplicationPolicy::kDefaultPrepend));
    auto handle = AggStageAstNodeHandle{extensionAstNode, kTestCapability};
    auto policy = handle->getFirstStageViewApplicationPolicy();
    ASSERT_EQ(policy, MongoExtensionFirstStageViewApplicationPolicy::kDefaultPrepend);
}

TEST_F(AggStageTest, ExtensionAstNodeCanReturnDoNothingViewPolicy) {
    auto extensionAstNode =
        new sdk::ExtensionAggStageAstNodeAdapter(ConfigurableViewPolicyExtensionAstNode::make(
            MongoExtensionFirstStageViewApplicationPolicy::kDoNothing));
    auto handle = AggStageAstNodeHandle{extensionAstNode, kTestCapability};
    auto policy = handle->getFirstStageViewApplicationPolicy();
    ASSERT_EQ(policy, MongoExtensionFirstStageViewApplicationPolicy::kDoNothing);
}

// AstNode that only supplies static properties and relies on the SDK's default view policy.
class PropertiesOnlyExtensionAstNode : public sdk::AggStageAstNode {
public:
    PropertiesOnlyExtensionAstNode(BSONObj properties)
        : sdk::AggStageAstNode("$propertiesOnly"), _properties(std::move(properties)) {}

    BSONObj getProperties() const override {
        return _properties;
    }

    std::unique_ptr<sdk::LogicalAggStage> promote(
        const ::MongoExtensionCatalogContext& catalogContext) const override {
        MONGO_UNIMPLEMENTED;
    }

    std::unique_ptr<sdk::AggStageAstNode> clone() const override {
        MONGO_UNIMPLEMENTED;
    }

    static inline std::unique_ptr<sdk::AggStageAstNode> make(BSONObj properties) {
        return std::make_unique<PropertiesOnlyExtensionAstNode>(std::move(properties));
    }

private:
    BSONObj _properties;
};

TEST_F(AggStageTest, SourceStageDefaultsToDefaultPrependViewPolicy) {
    auto extensionAstNode = new sdk::ExtensionAggStageAstNodeAdapter(
        PropertiesOnlyExtensionAstNode::make(BSON("requiresInputDocSource" << false)));
    auto handle = AggStageAstNodeHandle{extensionAstNode, kTestCapability};
    ASSERT_EQ(handle->getFirstStageViewApplicationPolicy(),
              MongoExtensionFirstStageViewApplicationPolicy::kDefaultPrepend);
}

TEST_F(AggStageTest, TransformStageDefaultsToDefaultPrependViewPolicy) {
    auto extensionAstNode = new sdk::ExtensionAggStageAstNodeAdapter(
        PropertiesOnlyExtensionAstNode::make(BSON("requiresInputDocSource" << true)));
    auto handle = AggStageAstNodeHandle{extensionAstNode, kTestCapability};
    ASSERT_EQ(handle->getFirstStageViewApplicationPolicy(),
              MongoExtensionFirstStageViewApplicationPolicy::kDefaultPrepend);
}

TEST_F(AggStageTest, StageWithEmptyPropertiesDefaultsToDefaultPrependViewPolicy) {
    auto extensionAstNode =
        new sdk::ExtensionAggStageAstNodeAdapter(PropertiesOnlyExtensionAstNode::make(BSONObj()));
    auto handle = AggStageAstNodeHandle{extensionAstNode, kTestCapability};
    ASSERT_EQ(handle->getFirstStageViewApplicationPolicy(),
              MongoExtensionFirstStageViewApplicationPolicy::kDefaultPrepend);
}

::MongoExtensionResolvedNamespace makeResolvedNamespace(std::string_view dbName,
                                                        std::string_view viewName) {
    return ::MongoExtensionResolvedNamespace{
        ::MongoExtensionNamespaceString{stringViewAsByteView(dbName),
                                        stringViewAsByteView(viewName)},
        0,
        nullptr};
}

TEST_F(AggStageTest, SourceStageRejectsViewsByDefault) {
    auto extensionAstNode = new sdk::ExtensionAggStageAstNodeAdapter(
        PropertiesOnlyExtensionAstNode::make(BSON("requiresInputDocSource" << false)));
    auto handle = AggStageAstNodeHandle{extensionAstNode, kTestCapability};

    ASSERT_THROWS_CODE(handle->bindResolvedNamespace(makeResolvedNamespace("testDb", "testView")),
                       DBException,
                       13844101);
}

TEST_F(AggStageTest, TransformStageAcceptsViewsByDefault) {
    auto extensionAstNode = new sdk::ExtensionAggStageAstNodeAdapter(
        PropertiesOnlyExtensionAstNode::make(BSON("requiresInputDocSource" << true)));
    auto handle = AggStageAstNodeHandle{extensionAstNode, kTestCapability};

    ASSERT_DOES_NOT_THROW(
        handle->bindResolvedNamespace(makeResolvedNamespace("testDb", "testView")));
}

TEST_F(AggStageTest, StageWithEmptyPropertiesAcceptsViewsByDefault) {
    auto extensionAstNode =
        new sdk::ExtensionAggStageAstNodeAdapter(PropertiesOnlyExtensionAstNode::make(BSONObj()));
    auto handle = AggStageAstNodeHandle{extensionAstNode, kTestCapability};

    ASSERT_DOES_NOT_THROW(
        handle->bindResolvedNamespace(makeResolvedNamespace("testDb", "testView")));
}

TEST_F(AggStageTest, ExtensionAstNodeCanBindResolvedNamespace) {
    auto astNodeImpl = ResolvedNamespaceBindingExtensionAstNode::make();
    auto* astNodeImplPtr =
        static_cast<ResolvedNamespaceBindingExtensionAstNode*>(astNodeImpl.get());
    auto extensionAstNode = new sdk::ExtensionAggStageAstNodeAdapter(std::move(astNodeImpl));
    auto handle = AggStageAstNodeHandle{extensionAstNode, kTestCapability};

    std::string dbName = "testDbName";
    std::string viewName = "testViewName";
    ::MongoExtensionNamespaceString nss{stringViewAsByteView(dbName.c_str()),
                                        stringViewAsByteView(viewName.c_str())};

    // Use a non-empty pipeline so we verify bindResolvedNamespace receives and stores pipeline
    // stages.
    BSONObj stage1 = BSON("$match" << BSON("x" << 1));
    BSONObj stage2 = BSON("$addFields" << BSON("y" << 2));
    std::vector<MongoExtensionByteView> pipelineViews = {
        mongo::extension::objAsByteView(stage1),
        mongo::extension::objAsByteView(stage2),
    };
    ::MongoExtensionResolvedNamespace resolvedNamespace{
        nss, pipelineViews.size(), pipelineViews.data()};

    handle->bindResolvedNamespace(resolvedNamespace);

    ASSERT_EQ(astNodeImplPtr->getBoundViewName(), viewName);
    ASSERT_EQ(astNodeImplPtr->getBoundDbName(), dbName);
    ASSERT_EQ(astNodeImplPtr->getBoundPipeline().size(), 2U);
    ASSERT_BSONOBJ_EQ(astNodeImplPtr->getBoundPipeline()[0], stage1);
    ASSERT_BSONOBJ_EQ(astNodeImplPtr->getBoundPipeline()[1], stage2);
}

TEST_F(AggStageTest, ExtensionAstNodeCanBindResolvedNamespaceIdentityView) {
    auto astNodeImpl = ResolvedNamespaceBindingExtensionAstNode::make();
    auto* astNodeImplPtr =
        static_cast<ResolvedNamespaceBindingExtensionAstNode*>(astNodeImpl.get());
    auto extensionAstNode = new sdk::ExtensionAggStageAstNodeAdapter(std::move(astNodeImpl));
    auto handle = AggStageAstNodeHandle{extensionAstNode, kTestCapability};

    std::string dbName = "testDbName";
    std::string viewName = "testViewName";
    ::MongoExtensionNamespaceString nss{stringViewAsByteView(dbName.c_str()),
                                        stringViewAsByteView(viewName.c_str())};
    ::MongoExtensionResolvedNamespace resolvedNamespace{nss, 0, nullptr};

    handle->bindResolvedNamespace(resolvedNamespace);

    ASSERT_EQ(astNodeImplPtr->getBoundViewName(), viewName);
    ASSERT_EQ(astNodeImplPtr->getBoundDbName(), dbName);
    ASSERT_EQ(astNodeImplPtr->getBoundPipeline().size(), 0U);
}

class CustomLogParseNode : public sdk::AggStageParseNode {
public:
    CustomLogParseNode(std::string_view stageName, BSONObj logSpec)
        : sdk::AggStageParseNode(stageName), _logSpec(logSpec.getOwned()) {}

    size_t getExpandedSize() const override {
        return 1;
    }

    std::vector<VariantNodeHandle> expand() const override {
        std::vector<VariantNodeHandle> expanded;
        expanded.emplace_back(sdk::makeNegotiatedHandle<AggStageAstNodeHandle>(
            new sdk::ExtensionAggStageAstNodeAdapter(
                shared_test_stages::TransformAggStageAstNode::make())));
        return expanded;
    }

    BSONObj getQueryShape(const QueryShapeOptsHandle&) const override {
        return BSONObj();
    }

    BSONObj toBsonForLog() const override {
        return BSON(
            _name << BSON("customLogSummary" << true << "fieldCount" << _logSpec.nFields()));
    }

    std::unique_ptr<sdk::AggStageParseNode> clone() const override {
        return std::make_unique<CustomLogParseNode>(_name, _logSpec);
    }

private:
    BSONObj _logSpec;
};

TEST_F(AggStageTest, ToBsonForLogIncludesCustomLogSummary) {
    auto logSpec = BSON("secret" << "don't log this" << "field2" << 42);
    auto parseNode = std::make_unique<CustomLogParseNode>("$customStage", logSpec);

    BSONObj logOutput = parseNode->toBsonForLog();

    ASSERT_TRUE(logOutput.hasField("$customStage"));
    BSONObj loggedStage = logOutput.getObjectField("$customStage");
    ASSERT_TRUE(loggedStage.getBoolField("customLogSummary"));
    ASSERT_EQ(loggedStage.getIntField("fieldCount"), 2);
    // Raw spec must not appear in log.
    ASSERT_FALSE(loggedStage.hasField("secret"));
}

class FilteredLogicalStage
    : public sdk::TestLogicalStage<sdk::shared_test_stages::TransformExecAggStage> {
public:
    static const BSONObj kFilter;

    FilteredLogicalStage()
        : sdk::TestLogicalStage<sdk::shared_test_stages::TransformExecAggStage>("$filteredStage",
                                                                                BSONObj()) {}

    BSONObj getFilter() const override {
        return kFilter;
    }

    std::unique_ptr<sdk::LogicalAggStage> clone() const override {
        return std::make_unique<FilteredLogicalStage>();
    }
};

const BSONObj FilteredLogicalStage::kFilter = BSON("field" << "value");

TEST_F(AggStageTest, GetFilterReturnsEmptyBSONObjByDefault) {
    auto logicalStage = new extension::sdk::ExtensionLogicalAggStageAdapter(
        sdk::shared_test_stages::TransformLogicalAggStage::make());
    auto handle = extension::LogicalAggStageHandle{logicalStage, kTestCapability};

    ASSERT_BSONOBJ_EQ(BSONObj(), handle->getFilter());
}

TEST_F(AggStageTest, GetFilterReturnsFilterWhenOverridden) {
    auto logicalStage = new extension::sdk::ExtensionLogicalAggStageAdapter(
        std::make_unique<FilteredLogicalStage>());
    auto handle = extension::LogicalAggStageHandle{logicalStage, kTestCapability};

    ASSERT_BSONOBJ_EQ(FilteredLogicalStage::kFilter, handle->getFilter());
}

class SkipStreamRecordingStage
    : public sdk::TestLogicalStage<sdk::shared_test_stages::TransformExecAggStage> {
public:
    boost::optional<::MongoExtensionStreamType> lastStreamType;

    SkipStreamRecordingStage()
        : sdk::TestLogicalStage<sdk::shared_test_stages::TransformExecAggStage>("$skipStreamStage",
                                                                                BSONObj()) {}

    void skipStream(::MongoExtensionStreamType streamType) override {
        lastStreamType = streamType;
    }

    std::unique_ptr<sdk::LogicalAggStage> clone() const override {
        return std::make_unique<SkipStreamRecordingStage>();
    }
};

TEST_F(AggStageTest, SkipStreamOverrideIsCalledWithCorrectStreamType) {
    auto skipStreamImpl = std::make_unique<SkipStreamRecordingStage>();
    auto* skipStreamPtr = skipStreamImpl.get();
    auto logicalStage =
        new extension::sdk::ExtensionLogicalAggStageAdapter(std::move(skipStreamImpl));
    auto handle = extension::LogicalAggStageHandle{logicalStage, kTestCapability};

    handle->skipStream(::MongoExtensionStreamType::kMongoExtensionStreamTypeMetaResult);

    ASSERT_TRUE(skipStreamPtr->lastStreamType.has_value());
    ASSERT_EQ(*skipStreamPtr->lastStreamType,
              ::MongoExtensionStreamType::kMongoExtensionStreamTypeMetaResult);
}

TEST_F(AggStageTest, SkipStreamDefaultNoOpDoesNotCrash) {
    auto logicalStage = new extension::sdk::ExtensionLogicalAggStageAdapter(
        sdk::shared_test_stages::TransformLogicalAggStage::make());
    auto handle = extension::LogicalAggStageHandle{logicalStage, kTestCapability};
    handle->skipStream(::MongoExtensionStreamType::kMongoExtensionStreamTypeDocResult);
}

}  // namespace

}  // namespace mongo::extension::sdk
