// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/exec/agg/internal_read_container_stage.h"

#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/exec/agg/document_source_to_stage_registry.h"
#include "mongo/db/pipeline/document_source_internal_read_container.h"
#include "mongo/db/pipeline/expression_context_for_test.h"
#include "mongo/db/repl/container_oplog_entry_serialization.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_init.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_manager.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_test_helpers.h"
#include "mongo/db/replicated_fast_count/size_count_store.h"
#include "mongo/db/service_context_test_fixture.h"
#include "mongo/db/shard_role/shard_catalog/catalog_test_fixture.h"
#include "mongo/db/storage/ident.h"
#include "mongo/db/storage/kv/kv_engine.h"
#include "mongo/db/storage/storage_engine.h"
#include "mongo/unittest/unittest.h"

#include <string_view>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>

namespace mongo {
namespace {

namespace test_helpers = replicated_fast_count::test_helpers;

using SizeEntry = replicated_fast_count::SizeCountStore::Entry;

// Idents are node-wide, so the stage runs as {aggregate: 1} against admin regardless of which
// collection owns the ident being read.
boost::intrusive_ptr<ExpressionContext> makeExpCtx(OperationContext* opCtx) {
    return make_intrusive<ExpressionContextForTest>(
        opCtx, NamespaceString::makeCollectionlessAggregateNSS(DatabaseName::kAdmin));
}

boost::intrusive_ptr<exec::agg::Stage> makeInternalReadContainerStage(
    const boost::intrusive_ptr<ExpressionContext>& expCtx, std::string_view ident) {
    DocumentSourceInternalReadContainerSpec spec;
    spec.setIdent(ident);
    auto ds = make_intrusive<DocumentSourceInternalReadContainer>(expCtx, std::move(spec));
    return exec::agg::buildStage(ds);
}

// Creates the containers and binds the manager's stores to them, this is what
// `setUpReplicatedFastCount()` does in production.
void initializeStoresAndManager(OperationContext* opCtx) {
    test_helpers::createContainerFastCountStores(opCtx);
    auto* engine = opCtx->getServiceContext()->getStorageEngine()->getEngine();
    replicated_fast_count::ReplicatedFastCountManager::get(opCtx->getServiceContext())
        .initializeContainerStores(
            engine->getRecordStore(opCtx,
                                   NamespaceString::kAdminCommandNamespace,
                                   ident::kFastCountMetadataStore,
                                   RecordStore::Options{.keyFormat = KeyFormat::String},
                                   /*uuid=*/boost::none),
            engine->getRecordStore(opCtx,
                                   NamespaceString::kAdminCommandNamespace,
                                   ident::kFastCountMetadataStoreTimestamps,
                                   RecordStore::Options{.keyFormat = KeyFormat::Long},
                                   /*uuid=*/boost::none));
}

std::vector<Document> runStage(const boost::intrusive_ptr<exec::agg::Stage>& stage) {
    std::vector<Document> docs;
    for (auto next = stage->getNext(); next.isAdvanced(); next = stage->getNext()) {
        docs.push_back(next.releaseDocument());
    }
    return docs;
}

// Decodes a document returned for the size store. The key is the raw UUID bytes, so it must be
// BinData rather than a string.
std::pair<UUID, SizeEntry> decodeSizeDoc(const Document& doc) {
    const BSONObj obj = doc.toBson();
    const auto key = repl::ContainerKey::parse(obj["k"]).getBytesKey();
    const auto value = repl::ContainerVal::parse(obj["v"]).data();
    return {UUID::fromCDR(ConstDataRange(key.data(), key.size())),
            replicated_fast_count::SizeCountStore::parseContainerValue(value)};
}

Timestamp decodeTimestampDoc(const Document& doc) {
    const BSONObj obj = doc.toBson();
    // The timestamp store has a single entry, keyed by the integer 0.
    ASSERT_EQ(0, repl::ContainerKey::parse(obj["k"]).getIntKey());
    const auto value = repl::ContainerVal::parse(obj["v"]).data();
    return BSONObj(value.data()).getField(replicated_fast_count::kValidAsOfKey).timestamp();
}

class InternalReadContainerStageTest : public CatalogTestFixture {
public:
    Options makeServiceContextOptions() override {
        return CatalogTestFixture::makeServiceContextOptions().setPersistenceProvider(
            std::make_unique<test_helpers::ReplicatedFastCountTestPersistenceProvider>());
    }

protected:
    void setUp() override {
        CatalogTestFixture::setUp();
        _expCtx = makeExpCtx(operationContext());
    }

    void tearDown() override {
        _expCtx.reset();
        CatalogTestFixture::tearDown();
    }

    boost::intrusive_ptr<exec::agg::Stage> buildStage(std::string_view ident) {
        return makeInternalReadContainerStage(_expCtx, ident);
    }

    replicated_fast_count::ReplicatedFastCountManager& manager() {
        return replicated_fast_count::ReplicatedFastCountManager::get(getServiceContext());
    }

    // Only valid once `initializeStoresAndManager()` has run.
    auto& sizeStore() {
        return *manager().getSizeCountStores_ForTest().first;
    }

    auto& timestampStore() {
        return *manager().getSizeCountStores_ForTest().second;
    }

    boost::intrusive_ptr<ExpressionContext> _expCtx;
};

TEST_F(InternalReadContainerStageTest, EmptyFastCountContainersReturnNoDocuments) {
    initializeStoresAndManager(operationContext());

    for (auto ident : {ident::kFastCountMetadataStore, ident::kFastCountMetadataStoreTimestamps}) {
        EXPECT_TRUE(runStage(buildStage(ident)).empty()) << ident;
    }
}

TEST_F(InternalReadContainerStageTest, ReadsEverySizeStoreEntry) {
    initializeStoresAndManager(operationContext());

    const SizeEntry entryA{
        .timestamp = Timestamp(10, 1), .size = 42, .count = 7, .hash = CollectionHash{43}};
    const SizeEntry entryB{.timestamp = Timestamp(11, 1),
                           .size = 5,
                           .count = 1,
                           .hash = CollectionHash{0xffff'ffff'ffff'ffd4ULL}};
    const UUID uuidA = UUID::gen();
    const UUID uuidB = UUID::gen();
    test_helpers::insertSizeCountEntry(operationContext(), sizeStore(), uuidA, entryA);
    test_helpers::insertSizeCountEntry(operationContext(), sizeStore(), uuidB, entryB);

    auto docs = runStage(buildStage(ident::kFastCountMetadataStore));
    ASSERT_EQ(2u, docs.size());

    absl::flat_hash_map<UUID, SizeEntry> found;
    for (const auto& doc : docs) {
        found.emplace(decodeSizeDoc(doc));
    }
    ASSERT_EQ(2u, found.size());
    EXPECT_EQ(entryA, found.at(uuidA));
    EXPECT_EQ(entryB, found.at(uuidB));
}

// Verifies an absent hash for a size count entry remains absent when processed through the
// `$_internalReadContainer` stage.
TEST_F(InternalReadContainerStageTest, SizeStoreEntryWithoutHashHasNoHash) {
    initializeStoresAndManager(operationContext());

    const SizeEntry entry{.timestamp = Timestamp(10, 1), .size = 42, .count = 7};
    ASSERT_FALSE(entry.hash);
    const UUID uuid = UUID::gen();
    test_helpers::insertSizeCountEntry(operationContext(), sizeStore(), uuid, entry);

    auto docs = runStage(buildStage(ident::kFastCountMetadataStore));
    ASSERT_EQ(1u, docs.size());
    const auto [foundUuid, foundEntry] = decodeSizeDoc(docs[0]);
    EXPECT_EQ(uuid, foundUuid);
    EXPECT_EQ(entry, foundEntry);
    EXPECT_FALSE(foundEntry.hash);
}

TEST_F(InternalReadContainerStageTest, ReadsTimestampStoreEntry) {
    initializeStoresAndManager(operationContext());
    test_helpers::insertSizeCountTimestamp(operationContext(), timestampStore(), Timestamp(10, 1));

    auto docs = runStage(buildStage(ident::kFastCountMetadataStoreTimestamps));
    ASSERT_EQ(1u, docs.size());
    EXPECT_EQ(Timestamp(10, 1), decodeTimestampDoc(docs[0]));
}

// Each ident must be served by its own store, never the other's.
TEST_F(InternalReadContainerStageTest, EachIdentReadsOnlyItsOwnContainer) {
    initializeStoresAndManager(operationContext());

    const SizeEntry entry{
        .timestamp = Timestamp(10, 1), .size = 42, .count = 7, .hash = CollectionHash{43}};
    const UUID uuid = UUID::gen();
    test_helpers::insertSizeCountEntry(operationContext(), sizeStore(), uuid, entry);
    test_helpers::insertSizeCountTimestamp(operationContext(), timestampStore(), Timestamp(20, 1));

    auto sizeDocs = runStage(buildStage(ident::kFastCountMetadataStore));
    ASSERT_EQ(1u, sizeDocs.size());
    const auto [foundUuid, foundEntry] = decodeSizeDoc(sizeDocs[0]);
    EXPECT_EQ(uuid, foundUuid);
    EXPECT_EQ(entry, foundEntry);

    auto timestampDocs = runStage(buildStage(ident::kFastCountMetadataStoreTimestamps));
    ASSERT_EQ(1u, timestampDocs.size());
    EXPECT_EQ(Timestamp(20, 1), decodeTimestampDoc(timestampDocs[0]));
}

TEST_F(InternalReadContainerStageTest, StaysAtEOFAfterExhaustion) {
    initializeStoresAndManager(operationContext());

    const SizeEntry entry{
        .timestamp = Timestamp(10, 1), .size = 1, .count = 1, .hash = CollectionHash{43}};
    test_helpers::insertSizeCountEntry(operationContext(), sizeStore(), UUID::gen(), entry);

    auto stage = buildStage(ident::kFastCountMetadataStore);
    ASSERT_EQ(1u, runStage(stage).size());
    ASSERT_TRUE(stage->getNext().isEOF());
    EXPECT_TRUE(stage->getNext().isEOF());
    EXPECT_TRUE(stage->getNext().isEOF());
}

// The ident exists on disk, but the manager has not been bound to the containers yet.
TEST_F(InternalReadContainerStageTest, UninitializedManagerStoresAreRejected) {
    test_helpers::createContainerFastCountStores(operationContext());
    for (auto ident : {ident::kFastCountMetadataStore, ident::kFastCountMetadataStoreTimestamps}) {
        auto stage = buildStage(ident);
        ASSERT_THROWS_CODE(stage->getNext(), DBException, ErrorCodes::NotYetInitialized) << ident;
    }
}

TEST_F(InternalReadContainerStageTest, MissingFastCountIdentIsRejected) {
    // Supported idents, but the containers were never created.
    for (auto ident : {ident::kFastCountMetadataStore, ident::kFastCountMetadataStoreTimestamps}) {
        auto stage = buildStage(ident);
        ASSERT_THROWS_CODE(stage->getNext(), DBException, ErrorCodes::NamespaceNotFound) << ident;
    }
}

// A node without local storage (e.g. a router) has no storage engine. Use a bare ServiceContext
// fixture, which never installs one.
using InternalReadContainerStageNoStorageEngineTest = ServiceContextTest;

TEST_F(InternalReadContainerStageNoStorageEngineTest, NoStorageEngineIsRejected) {
    ASSERT_FALSE(getServiceContext()->getStorageEngine());

    auto opCtx = makeOperationContext();
    auto stage =
        makeInternalReadContainerStage(makeExpCtx(opCtx.get()), ident::kFastCountMetadataStore);
    ASSERT_THROWS_CODE(stage->getNext(), DBException, ErrorCodes::IllegalOperation);
}

}  // namespace
}  // namespace mongo
