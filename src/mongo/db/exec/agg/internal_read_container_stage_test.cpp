// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/exec/agg/internal_read_container_stage.h"

#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/exec/agg/document_source_to_stage_registry.h"
#include "mongo/db/pipeline/document_source_internal_read_container.h"
#include "mongo/db/pipeline/expression_context_for_test.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_init.h"
#include "mongo/db/service_context_test_fixture.h"
#include "mongo/db/shard_role/shard_catalog/catalog_test_fixture.h"
#include "mongo/db/storage/ident.h"
#include "mongo/unittest/unittest.h"

namespace mongo {
namespace {

class InternalReadContainerStageTest : public CatalogTestFixture {
protected:
    void setUp() override {
        CatalogTestFixture::setUp();
        // Idents are node-wide, so the stage runs as {aggregate: 1} against admin regardless of
        // which collection owns the ident being read.
        _expCtx = make_intrusive<ExpressionContextForTest>(
            operationContext(),
            NamespaceString::makeCollectionlessAggregateNSS(DatabaseName::kAdmin));
    }

    void tearDown() override {
        _expCtx.reset();
        CatalogTestFixture::tearDown();
    }

    boost::intrusive_ptr<exec::agg::Stage> buildStage(const std::string& ident) {
        auto ds = DocumentSourceInternalReadContainer::createFromBson(
            BSON("$_internalReadContainer" << BSON("ident" << ident)).firstElement(), _expCtx);
        return exec::agg::buildStage(ds);
    }

    boost::intrusive_ptr<ExpressionContext> _expCtx;
};

TEST_F(InternalReadContainerStageTest, FastCountIdentsAreAccepted) {
    // Create the fast count containers the same way production does.
    ASSERT_OK(createInternalFastCountContainers(operationContext(),
                                                NamespaceString::kAdminCommandNamespace,
                                                ident::kFastCountMetadataStore,
                                                KeyFormat::String,
                                                ident::kFastCountMetadataStoreTimestamps,
                                                KeyFormat::Long,
                                                /*writeToOplog=*/false));

    for (auto ident : {ident::kFastCountMetadataStore, ident::kFastCountMetadataStoreTimestamps}) {
        auto stage = buildStage(std::string{ident});
        // TODO SERVER-139578: Assert returned documents.
        ASSERT_DOES_NOT_THROW(stage->getNext()) << ident;
    }
}

TEST_F(InternalReadContainerStageTest, MissingFastCountIdentIsRejected) {
    // Supported ident, but the containers were never created.
    auto stage = buildStage(std::string{ident::kFastCountMetadataStore});
    ASSERT_THROWS_CODE(stage->getNext(), DBException, ErrorCodes::NamespaceNotFound);
}

// A node without local storage (e.g. a router) has no storage engine. Use a bare ServiceContext
// fixture, which never installs one.
using InternalReadContainerStageNoStorageEngineTest = ServiceContextTest;

TEST_F(InternalReadContainerStageNoStorageEngineTest, NoStorageEngineIsRejected) {
    ASSERT_FALSE(getServiceContext()->getStorageEngine());

    auto opCtx = makeOperationContext();
    auto expCtx = make_intrusive<ExpressionContextForTest>(
        opCtx.get(), NamespaceString::makeCollectionlessAggregateNSS(DatabaseName::kAdmin));
    auto ds = DocumentSourceInternalReadContainer::createFromBson(
        BSON("$_internalReadContainer" << BSON("ident" << ident::kFastCountMetadataStore))
            .firstElement(),
        expCtx);
    auto stage = exec::agg::buildStage(ds);
    ASSERT_THROWS_CODE(stage->getNext(), DBException, ErrorCodes::IllegalOperation);
}

}  // namespace
}  // namespace mongo
