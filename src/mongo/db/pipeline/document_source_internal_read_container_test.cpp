// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/pipeline/document_source_internal_read_container.h"

#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/database_name.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/pipeline/aggregation_context_fixture.h"
#include "mongo/db/storage/ident.h"
#include "mongo/db/topology/cluster_role.h"
#include "mongo/unittest/assert.h"
#include "mongo/unittest/framework.h"
#include "mongo/unittest/server_parameter_guard.h"

namespace mongo {
namespace {

/**
 * Parse-time tests for `$_internalReadContainer` ({$_internalReadContainer: {ident: "<ident>"}}).
 */
class DocumentSourceInternalReadContainerTest : public AggregationContextFixture {
protected:
    // Modifies the `ExpressionContext` to reflect when a pipeline is run with {aggregate: 1}
    // against the admin database. This signals that `ident` provided is node specific, not
    // collection specific.
    void useCollectionlessNamespace() {
        getExpCtx()->setNamespaceString(
            NamespaceString::makeCollectionlessAggregateNSS(DatabaseName::kAdmin));
    }
};

std::unique_ptr<InternalReadContainerLiteParsed> liteParse(const BSONObj& spec) {
    return InternalReadContainerLiteParsed::parse(
        NamespaceString::makeCollectionlessAggregateNSS(DatabaseName::kAdmin),
        spec.firstElement(),
        LiteParserOptions{});
}

TEST_F(DocumentSourceInternalReadContainerTest, LiteParsedValidateAcceptsWhenFeatureFlagEnabled) {
    unittest::ServerParameterGuard flag("featureFlagReplicatedFastCount", true);
    auto liteParsed = liteParse(
        BSON("$_internalReadContainer" << BSON("ident" << ident::kFastCountMetadataStore)));

    ASSERT_DOES_NOT_THROW(liteParsed->validate(getOpCtx()));
}

TEST_F(DocumentSourceInternalReadContainerTest, LiteParsedValidateRejectsWhenFeatureFlagDisabled) {
    unittest::ServerParameterGuard flag("featureFlagReplicatedFastCount", false);
    auto liteParsed = liteParse(
        BSON("$_internalReadContainer" << BSON("ident" << ident::kFastCountMetadataStore)));

    ASSERT_THROWS_CODE(
        liteParsed->validate(getOpCtx()), DBException, ErrorCodes::QueryFeatureNotAllowed);
}

TEST_F(DocumentSourceInternalReadContainerTest, CreateFromBsonParsesFastCountIdents) {
    useCollectionlessNamespace();

    for (auto ident : {ident::kFastCountMetadataStore, ident::kFastCountMetadataStoreTimestamps}) {
        auto spec = BSON("$_internalReadContainer" << BSON("ident" << ident));

        auto stage =
            DocumentSourceInternalReadContainer::createFromBson(spec.firstElement(), getExpCtx());

        auto* typed = dynamic_cast<DocumentSourceInternalReadContainer*>(stage.get());
        ASSERT(typed) << ident;
        EXPECT_EQ(typed->getSpec().getIdent(), ident);
        EXPECT_EQ(typed->getSourceName(), DocumentSourceInternalReadContainer::kStageName);
    }
}

TEST_F(DocumentSourceInternalReadContainerTest, CreateFromBsonRejectsNonFastCountIdents) {
    useCollectionlessNamespace();
    std::string identWithNull{ident::kFastCountMetadataStore};
    identWithNull.push_back('\0');
    identWithNull += "suffix";

    for (const std::string& ident : {std::string{"my-ident"},
                                     std::string{ident::kMdbCatalog},
                                     std::string{},
                                     std::string{"foo"},
                                     std::string{"collection-does-not-exist"},
                                     std::string{"table:collection-1"},
                                     std::string{"../collection-1"},
                                     identWithNull}) {
        auto spec = BSON("$_internalReadContainer" << BSON("ident" << ident));

        ASSERT_THROWS_CODE(
            DocumentSourceInternalReadContainer::createFromBson(spec.firstElement(), getExpCtx()),
            DBException,
            ErrorCodes::NotImplemented)
            << ident;
    }
}

// An ident containing a null character is never valid, regardless of which containers the stage
// supports scanning.
TEST_F(DocumentSourceInternalReadContainerTest, CreateFromBsonRejectsIdentsWithNullCharacters) {
    using namespace std::string_view_literals;
    useCollectionlessNamespace();

    struct TestCase {
        std::string_view description;
        std::string_view ident;
    };

    for (const auto& [description, ident] : {
             TestCase{"all null characters", "\0\0\0"sv},
             TestCase{"null characters at the start", "\0my-ident"sv},
             TestCase{"null characters at the end", "my-ident\0"sv},
             TestCase{"null characters in the middle", "my\0-ident"sv},
         }) {
        auto spec = BSON("$_internalReadContainer" << BSON("ident" << ident));

        EXPECT_THROW(
            DocumentSourceInternalReadContainer::createFromBson(spec.firstElement(), getExpCtx()),
            DBException)
            << description;
    }
}

TEST_F(DocumentSourceInternalReadContainerTest, CreateFromBsonRejectsNonObject) {
    useCollectionlessNamespace();
    auto spec = BSON("$_internalReadContainer" << "my-ident");

    ASSERT_THROWS_CODE(
        DocumentSourceInternalReadContainer::createFromBson(spec.firstElement(), getExpCtx()),
        DBException,
        13957301);
}

TEST_F(DocumentSourceInternalReadContainerTest, CreateFromBsonRejectsCollectionNamespace) {
    // Idents are node wide and not owned by any collection, so the stage must be run as a
    // collectionless aggregate ({aggregate: 1}). The fixture's default namespace is a collection
    // namespace, so parsing must be rejected.
    auto spec = BSON("$_internalReadContainer" << BSON("ident" << ident::kFastCountMetadataStore));

    ASSERT_THROWS_CODE(
        DocumentSourceInternalReadContainer::createFromBson(spec.firstElement(), getExpCtx()),
        DBException,
        13957302);
}

TEST_F(DocumentSourceInternalReadContainerTest, CreateFromBsonRejectsNonAdminDatabase) {
    getExpCtx()->setNamespaceString(NamespaceString::makeCollectionlessAggregateNSS(
        DatabaseName::createDatabaseName_forTest(boost::none, "test")));
    auto spec = BSON("$_internalReadContainer" << BSON("ident" << ident::kFastCountMetadataStore));

    ASSERT_THROWS_CODE(
        DocumentSourceInternalReadContainer::createFromBson(spec.firstElement(), getExpCtx()),
        DBException,
        13957302);
}

TEST_F(DocumentSourceInternalReadContainerTest, CreateFromBsonRejectsMissingIdent) {
    useCollectionlessNamespace();
    auto spec = BSON("$_internalReadContainer" << BSONObj());

    ASSERT_THROWS_CODE(
        DocumentSourceInternalReadContainer::createFromBson(spec.firstElement(), getExpCtx()),
        DBException,
        ErrorCodes::IDLFailedToParse);
}

TEST_F(DocumentSourceInternalReadContainerTest, CreateFromBsonRejectsNonStringIdent) {
    useCollectionlessNamespace();
    auto spec = BSON("$_internalReadContainer" << BSON("ident" << 1));

    ASSERT_THROWS_CODE(
        DocumentSourceInternalReadContainer::createFromBson(spec.firstElement(), getExpCtx()),
        DBException,
        ErrorCodes::TypeMismatch);
}

TEST_F(DocumentSourceInternalReadContainerTest, SerializeRoundTrips) {
    useCollectionlessNamespace();
    auto spec = BSON("$_internalReadContainer" << BSON("ident" << ident::kFastCountMetadataStore));

    auto stage =
        DocumentSourceInternalReadContainer::createFromBson(spec.firstElement(), getExpCtx());

    ASSERT_BSONOBJ_EQ(stage->serialize().getDocument().toBson(), spec);
}

// Runs with the router cluster role so that `validate()` sees a router `OperationContext`.
class DocumentSourceInternalReadContainerRouterTest
    : public DocumentSourceInternalReadContainerTest {
protected:
    boost::optional<ClusterRole> getClusterRoleOverride() const override {
        return ClusterRole{ClusterRole::RouterServer};
    }
};

TEST_F(DocumentSourceInternalReadContainerRouterTest, LiteParsedValidateRejectsRouter) {
    unittest::ServerParameterGuard flag("featureFlagReplicatedFastCount", false);
    auto liteParsed = liteParse(
        BSON("$_internalReadContainer" << BSON("ident" << ident::kFastCountMetadataStore)));

    ASSERT_THROWS_CODE(liteParsed->validate(getOpCtx()), DBException, ErrorCodes::IllegalOperation);
}
}  // namespace
}  // namespace mongo
