// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/repl/oplog_entry.h"

#include "mongo/base/status.h"
#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/oid.h"
#include "mongo/bson/timestamp.h"
#include "mongo/bson/unordered_fields_bsonobj_comparator.h"
#include "mongo/db/index_builds/index_build_oplog_entry.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/repl/container_oplog_entry_gen.h"
#include "mongo/db/repl/create_oplog_entry_gen.h"
#include "mongo/db/repl/oplog_entry_gen.h"
#include "mongo/db/repl/oplog_entry_test_helpers.h"
#include "mongo/db/repl/optime.h"
#include "mongo/db/repl/optime_base_gen.h"
#include "mongo/db/repl/replication_consistency_markers.h"
#include "mongo/db/service_context_d_test_fixture.h"
#include "mongo/db/session/logical_session_id.h"
#include "mongo/db/session/logical_session_id_helpers.h"
#include "mongo/db/shard_role/shard_catalog/collection_options.h"
#include "mongo/db/storage/ident.h"
#include "mongo/db/tenant_id.h"
#include "mongo/db/version_context.h"
#include "mongo/idl/idl_parser.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/time_support.h"
#include "mongo/util/uuid.h"
#include "mongo/util/version/releases.h"

#include <array>
#include <memory>
#include <string_view>
#include <vector>

#include <boost/cstdint.hpp>
#include <boost/optional/optional.hpp>
#include <fmt/format.h>

namespace mongo {
namespace repl {
namespace {

class OplogEntryTest : public ServiceContextMongoDTest {
protected:
    void setUp() override {
        // Set up mongod.
        ServiceContextMongoDTest::setUp();
        _opCtx = cc().makeOperationContext();
    }

protected:
    const OpTime entryOpTime{Timestamp(3, 4), 5};
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("foo", "bar");
    const int docId{17};
    ServiceContext::UniqueOperationContext _opCtx;
};

TEST_F(OplogEntryTest, Update) {
    const BSONObj doc = BSON("_id" << docId);
    const BSONObj update = BSON("$set" << BSON("a" << 4));
    const auto entry = makeUpdateDocumentOplogEntry(entryOpTime, nss, doc, update);

    ASSERT_FALSE(entry.isCommand());
    ASSERT_FALSE(entry.isPartialTransaction());
    ASSERT(entry.isCrudOpType());
    ASSERT_FALSE(entry.isContainerOpType());
    ASSERT_FALSE(entry.shouldPrepare());
    ASSERT_BSONOBJ_EQ(entry.getIdElement().wrap("_id"), doc);
    ASSERT_BSONOBJ_EQ(entry.getOperationToApply(), update);
    ASSERT_BSONOBJ_EQ(entry.getObjectContainingDocumentKey(), doc);
    ASSERT(entry.getCommandType() == OplogEntry::CommandType::kNotCommand);
    ASSERT_EQ(entry.getOpTime(), entryOpTime);
    ASSERT(!entry.getTid());
}

TEST_F(OplogEntryTest, Insert) {
    const BSONObj doc = BSON("_id" << docId << "a" << 5);
    const auto entry = makeInsertDocumentOplogEntry(entryOpTime, nss, doc);

    ASSERT_FALSE(entry.isCommand());
    ASSERT_FALSE(entry.isPartialTransaction());
    ASSERT(entry.isCrudOpType());
    ASSERT_FALSE(entry.isContainerOpType());
    ASSERT_FALSE(entry.shouldPrepare());
    EXPECT_FALSE(entry.applyOpsIsMarkedRetryable());
    ASSERT_BSONOBJ_EQ(entry.getIdElement().wrap("_id"), BSON("_id" << docId));
    ASSERT_BSONOBJ_EQ(entry.getOperationToApply(), doc);
    ASSERT_BSONOBJ_EQ(entry.getObjectContainingDocumentKey(), doc);
    ASSERT(entry.getCommandType() == OplogEntry::CommandType::kNotCommand);
    ASSERT_EQ(entry.getOpTime(), entryOpTime);
    ASSERT(!entry.getTid());
}

TEST_F(OplogEntryTest, Delete) {
    const BSONObj doc = BSON("_id" << docId);
    const auto entry = makeDeleteDocumentOplogEntry(entryOpTime, nss, doc);

    ASSERT_FALSE(entry.isCommand());
    ASSERT_FALSE(entry.isPartialTransaction());
    ASSERT(entry.isCrudOpType());
    ASSERT_FALSE(entry.isContainerOpType());
    ASSERT_FALSE(entry.shouldPrepare());
    ASSERT_BSONOBJ_EQ(entry.getIdElement().wrap("_id"), doc);
    ASSERT_BSONOBJ_EQ(entry.getOperationToApply(), doc);
    ASSERT_BSONOBJ_EQ(entry.getObjectContainingDocumentKey(), doc);
    ASSERT(entry.getCommandType() == OplogEntry::CommandType::kNotCommand);
    ASSERT_EQ(entry.getOpTime(), entryOpTime);
    ASSERT(!entry.getTid());
}

TEST_F(OplogEntryTest, Create) {
    CollectionOptions opts;
    opts.capped = true;
    opts.cappedSize = 15;
    opts.uuid = UUID::gen();

    // The 'object' document shouldn't contain the 'uuid' as it is specified at the top level.
    const auto oplogEntryObjectDoc =
        MutableOplogEntry::makeCreateCollObject(nss, opts, /*idIndex=*/BSONObj());
    ASSERT_BSONOBJ_EQ(oplogEntryObjectDoc,
                      BSON("create" << nss.coll() << "capped" << true << "size" << 15));

    const auto entry = makeCommandOplogEntry(
        entryOpTime, nss, oplogEntryObjectDoc, /*object2=*/boost::none, opts.uuid);

    ASSERT(entry.isCommand());
    ASSERT_FALSE(entry.isPartialTransaction());
    ASSERT_FALSE(entry.isCrudOpType());
    ASSERT_FALSE(entry.isContainerOpType());
    ASSERT_FALSE(entry.shouldPrepare());
    ASSERT_BSONOBJ_EQ(oplogEntryObjectDoc, entry.getOperationToApply());
    ASSERT(entry.getCommandType() == OplogEntry::CommandType::kCreate);
    ASSERT_EQ(entry.getOpTime(), entryOpTime);
    ASSERT_EQ(entry.getUuid(), opts.uuid);
    ASSERT(!entry.getTid());
    ASSERT(!entry.getObject2());
}

TEST_F(OplogEntryTest, CreateWithRecordIdsReplicatedFalse) {
    CollectionOptions opts;
    opts.capped = true;
    opts.cappedSize = 15;
    opts.uuid = UUID::gen();

    // The 'object' document shouldn't contain the 'uuid' as it is specified at the top level.
    const auto oplogEntryObjectDoc = MutableOplogEntry::makeCreateCollObject(
        nss, opts, /*idIndex=*/BSONObj(), /*recordIdsReplicated=*/false);
    ASSERT_BSONOBJ_EQ(oplogEntryObjectDoc,
                      BSON("create" << nss.coll() << "capped" << true << "size" << 15
                                    << "recordIdsReplicated" << false));

    const auto entry = makeCommandOplogEntry(
        entryOpTime, nss, oplogEntryObjectDoc, /*object2=*/boost::none, opts.uuid);

    ASSERT(entry.isCommand());
    ASSERT_FALSE(entry.isPartialTransaction());
    ASSERT_FALSE(entry.isCrudOpType());
    ASSERT_FALSE(entry.isContainerOpType());
    ASSERT_FALSE(entry.shouldPrepare());
    ASSERT_BSONOBJ_EQ(oplogEntryObjectDoc, entry.getOperationToApply());
    ASSERT(entry.getCommandType() == OplogEntry::CommandType::kCreate);
    ASSERT_EQ(entry.getOpTime(), entryOpTime);
    ASSERT_EQ(entry.getUuid(), opts.uuid);
    ASSERT(!entry.getTid());
    ASSERT(!entry.getObject2());
    ASSERT_TRUE(entry.getObject().hasField("recordIdsReplicated"));
    ASSERT_FALSE(entry.getObject().getBoolField("recordIdsReplicated"));
}

TEST_F(OplogEntryTest, CreateWithRecordIdsReplicatedTrue) {
    CollectionOptions opts;
    opts.capped = true;
    opts.cappedSize = 15;
    opts.uuid = UUID::gen();

    // The 'object' document shouldn't contain the 'uuid' as it is specified at the top level.
    const auto oplogEntryObjectDoc = MutableOplogEntry::makeCreateCollObject(
        nss, opts, /*idIndex=*/BSONObj(), /*recordIdsReplicated=*/true);
    ASSERT_BSONOBJ_EQ(oplogEntryObjectDoc,
                      BSON("create" << nss.coll() << "capped" << true << "size" << 15
                                    << "recordIdsReplicated" << true));

    const auto entry = makeCommandOplogEntry(
        entryOpTime, nss, oplogEntryObjectDoc, /*object2=*/boost::none, opts.uuid);

    ASSERT(entry.isCommand());
    ASSERT_FALSE(entry.isPartialTransaction());
    ASSERT_FALSE(entry.isCrudOpType());
    ASSERT_FALSE(entry.isContainerOpType());
    ASSERT_FALSE(entry.shouldPrepare());
    ASSERT_BSONOBJ_EQ(oplogEntryObjectDoc, entry.getOperationToApply());
    ASSERT(entry.getCommandType() == OplogEntry::CommandType::kCreate);
    ASSERT_EQ(entry.getOpTime(), entryOpTime);
    ASSERT_EQ(entry.getUuid(), opts.uuid);
    ASSERT(!entry.getTid());
    ASSERT(!entry.getObject2());
    ASSERT_TRUE(entry.getObject().hasField("recordIdsReplicated"));
    ASSERT_TRUE(entry.getObject().getBoolField("recordIdsReplicated"));
}

TEST_F(OplogEntryTest, CreateWithCatalogIdentifier) {
    CollectionOptions opts;
    opts.capped = true;
    opts.cappedSize = 15;
    opts.uuid = UUID::gen();

    const auto oplogEntryObjectDoc =
        MutableOplogEntry::makeCreateCollObject(nss, opts, /*idIndex=*/BSONObj());
    ASSERT_BSONOBJ_EQ(oplogEntryObjectDoc,
                      BSON("create" << nss.coll() << "capped" << true << "size" << 15));

    // Oplog entries generated with 'featureFlagReplicateLocalCatalogIdentifiers' enabled include
    // catalog identifier information in the 'o2' field.
    RecordId catalogId = RecordId(1);
    std::string identUniqueTag = "collection_ident";
    std::string idIndexIdentUniqueTag = "id_index_ident";
    const auto oplogEntryObject2Doc = MutableOplogEntry::makeCreateCollObject2(
        catalogId, identUniqueTag, std::string_view(idIndexIdentUniqueTag));
    ASSERT_BSONOBJ_EQ(oplogEntryObject2Doc,
                      BSON("catalogId" << 1 << "ident" << identUniqueTag << "idIndexIdent"
                                       << idIndexIdentUniqueTag));

    const auto entry = makeCommandOplogEntry(
        entryOpTime, nss, oplogEntryObjectDoc, oplogEntryObject2Doc, opts.uuid);

    ASSERT(entry.isCommand());
    ASSERT_FALSE(entry.isPartialTransaction());
    ASSERT_FALSE(entry.isCrudOpType());
    ASSERT_FALSE(entry.isContainerOpType());
    ASSERT_FALSE(entry.shouldPrepare());
    ASSERT_BSONOBJ_EQ(oplogEntryObjectDoc, entry.getOperationToApply());
    ASSERT(entry.getCommandType() == OplogEntry::CommandType::kCreate);
    ASSERT_EQ(entry.getOpTime(), entryOpTime);
    ASSERT_EQ(entry.getUuid(), opts.uuid);
    ASSERT(!entry.getTid());
    ASSERT(entry.getObject2());
    ASSERT_BSONOBJ_EQ(*entry.getObject2(), oplogEntryObject2Doc);
}

TEST_F(OplogEntryTest, CreateO2RoundTrip) {
    // Tests the 'o2' object for a create oplog entry can be parsed and serialized back to its
    // original form when supplied with catalog identifiers.

    RecordId catalogId = RecordId(1);
    std::string identUniqueTag = "collection_ident";
    std::string idIndexIdentUniqueTag = "id_index_ident";
    const auto rawO2 = MutableOplogEntry::makeCreateCollObject2(
        catalogId, identUniqueTag, std::string_view(idIndexIdentUniqueTag));

    // Test parsing of 'o2' BSON.
    const auto parsedO2 = CreateOplogEntryO2::parse(rawO2, IDLParserContext("createOplogEntryO2"));
    const auto& parsedCatalogId = parsedO2.getCatalogId();
    const auto& parsedIdent = parsedO2.getIdent();
    const auto& parsedIdIndexIdent = parsedO2.getIdIndexIdent();

    ASSERT_EQ(catalogId, parsedCatalogId);
    ASSERT_EQ(identUniqueTag, parsedIdent);
    ASSERT(parsedIdIndexIdent);
    ASSERT_EQ(idIndexIdentUniqueTag, *parsedIdIndexIdent);

    // Confirm the parsed information can be round-tripped back to BSON.
    const auto serializedO2 = parsedO2.toBSON();
    ASSERT_BSONOBJ_EQ(rawO2, serializedO2);
}

TEST_F(OplogEntryTest, CreateIndexesO2RoundTrip) {
    // Tests the 'o2' object for a createIndexes oplog entry can be parsed and serialized back to
    // its original form when supplied with catalog identifiers.

    std::string indexIdentUniqueTag = "index_ident";
    const auto rawO2 = BSON("indexIdent" << indexIdentUniqueTag);
    // Test parsing of 'o2' BSON.
    const auto parsedO2 =
        CreateIndexesOplogEntryO2::parse(rawO2, IDLParserContext("createIndexesOplogEntryO2"));
    const auto& parsedIndexIdent = parsedO2.getIndexIdent();

    ASSERT_EQ(indexIdentUniqueTag, parsedIndexIdent);

    // Confirm the parsed information can be round-tripped back to BSON.
    const auto serializedO2 = parsedO2.toBSON();
    ASSERT_BSONOBJ_EQ(rawO2, serializedO2);
}

TEST_F(OplogEntryTest, IndexBuildO2RoundTrip) {
    // Tests the 'o2' object for a startIndexBuild/commitIndexBuild oplog entry can be parsed and
    // serialized back to its original form when supplied with catalog identifiers.

    std::string indexIdentUniqueTag = "index_ident";
    const auto rawO2 = BSON("indexes" << BSON_ARRAY(BSON("indexIdent" << indexIdentUniqueTag)));
    // Test parsing of 'o2' BSON.
    const auto parsedO2 =
        IndexBuildOplogEntryO2::parse(rawO2, IDLParserContext("indexBuildOplogEntryO2"));
    const auto& parsedIndexes = parsedO2.getIndexes();

    ASSERT_EQ(parsedIndexes.size(), 1);
    ASSERT_EQ(parsedIndexes[0].getIndexIdent(), indexIdentUniqueTag);
    ASSERT_FALSE(parsedIndexes[0].getInternalIdents());

    // Confirm the parsed information can be round-tripped back to BSON.
    const auto serializedO2 = parsedO2.toBSON();
    ASSERT_BSONOBJ_EQ(rawO2, serializedO2);

    const auto rawO2WithInternalIdents =
        BSON("indexes" << BSON_ARRAY(
                 BSON("indexIdent" << indexIdentUniqueTag << "internalIdents"
                                   << BSON("sorterIdent" << "internal-sorter-a"
                                                         << "sideWritesIdent"
                                                         << "internal-sideWrites-a"
                                                         << "skippedRecordsIdent"
                                                         << "internal-skippedRecords-a"
                                                         << "constraintViolationsIdent"
                                                         << "internal-constraintViolations-a"))));
    const auto parsedO2WithInternalIdents = IndexBuildOplogEntryO2::parse(
        rawO2WithInternalIdents, IDLParserContext("indexBuildOplogEntryO2"));
    const auto& parsedIndexesWithInternalIdents = parsedO2WithInternalIdents.getIndexes();

    ASSERT_EQ(parsedIndexesWithInternalIdents.size(), 1);
    EXPECT_EQ(parsedIndexesWithInternalIdents[0].getIndexIdent(), indexIdentUniqueTag);
    ASSERT(parsedIndexesWithInternalIdents[0].getInternalIdents());
    EXPECT_EQ(parsedIndexesWithInternalIdents[0].getInternalIdents()->getSorterIdent(),
              "internal-sorter-a");
    EXPECT_EQ(parsedIndexesWithInternalIdents[0]
                  .getInternalIdents()
                  ->getConstraintViolationsIdent()
                  .value_or(""),
              "internal-constraintViolations-a");

    const auto serializedO2WithInternalIdents = parsedO2WithInternalIdents.toBSON();
    ASSERT_BSONOBJ_EQ(rawO2WithInternalIdents, serializedO2WithInternalIdents);

    const auto rawO2WithoutConstraintViolations =
        BSON("indexes" << BSON_ARRAY(BSON("indexIdent"
                                          << indexIdentUniqueTag << "internalIdents"
                                          << BSON("sorterIdent" << "internal-sorter-b"
                                                                << "sideWritesIdent"
                                                                << "internal-sideWrites-b"
                                                                << "skippedRecordsIdent"
                                                                << "internal-skippedRecords-b"))));
    const auto parsedO2WithoutConstraintViolations = IndexBuildOplogEntryO2::parse(
        rawO2WithoutConstraintViolations, IDLParserContext("indexBuildOplogEntryO2"));
    const auto& parsedIndexesWithoutConstraintViolations =
        parsedO2WithoutConstraintViolations.getIndexes();

    ASSERT_EQ(parsedIndexesWithoutConstraintViolations.size(), 1);
    EXPECT_EQ(parsedIndexesWithoutConstraintViolations[0].getIndexIdent(), indexIdentUniqueTag);
    ASSERT(parsedIndexesWithoutConstraintViolations[0].getInternalIdents());
    EXPECT_FALSE(parsedIndexesWithoutConstraintViolations[0]
                     .getInternalIdents()
                     ->getConstraintViolationsIdent());

    const auto serializedO2WithoutConstraintViolations =
        parsedO2WithoutConstraintViolations.toBSON();
    ASSERT_BSONOBJ_EQ(rawO2WithoutConstraintViolations, serializedO2WithoutConstraintViolations);
}

TEST_F(OplogEntryTest, ContainerInsert) {
    std::string_view containerIdent = "container_ident";
    auto key = BSONBinData("k", 1, BinDataType::BinDataGeneral);
    auto value = BSONBinData("v", 1, BinDataType::BinDataGeneral);
    auto entry = makeContainerInsertOplogEntry(entryOpTime, containerIdent, key, value);

    ASSERT_FALSE(entry.isCommand());
    ASSERT_FALSE(entry.isPartialTransaction());
    ASSERT_FALSE(entry.isCrudOpType());
    ASSERT_TRUE(entry.isContainerOpType());
    ASSERT_FALSE(entry.shouldPrepare());
    ASSERT_BSONOBJ_EQ(entry.getOperationToApply(),
                      BSON("k" << BSONBinData(key.data, key.length, key.type) << "v"
                               << BSONBinData(value.data, value.length, value.type)));
    ASSERT_EQ(entry.getCommandType(), OplogEntry::CommandType::kNotCommand);
    ASSERT_EQ(entry.getOpTime(), entryOpTime);
    ASSERT_FALSE(entry.getTid());
}

TEST_F(OplogEntryTest, ContainerDelete) {
    std::string_view containerIdent = "container_ident";
    auto key = BSONBinData("k", 1, BinDataType::BinDataGeneral);
    auto entry = makeContainerDeleteOplogEntry(entryOpTime, containerIdent, key);

    ASSERT_FALSE(entry.isCommand());
    ASSERT_FALSE(entry.isPartialTransaction());
    ASSERT_FALSE(entry.isCrudOpType());
    ASSERT_TRUE(entry.isContainerOpType());
    ASSERT_FALSE(entry.shouldPrepare());
    ASSERT_BSONOBJ_EQ(entry.getOperationToApply(),
                      BSON("k" << BSONBinData(key.data, key.length, key.type)));
    ASSERT_EQ(entry.getCommandType(), OplogEntry::CommandType::kNotCommand);
    ASSERT_EQ(entry.getOpTime(), entryOpTime);
    ASSERT_FALSE(entry.getTid());
}

TEST_F(OplogEntryTest, ContainerInsertParse) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.coll");

    const std::string ident = "test_ident";

    const BSONObj oplogBson = [&] {
        BSONObjBuilder bob;
        bob.append("ts", Timestamp(1, 1));
        bob.append("t", 1LL);
        bob.append("op", "ci");
        bob.append("ns", nss.ns_forTest());
        bob.append("container", ident);
        bob.append("wall", Date_t());

        BSONObjBuilder oBuilder(bob.subobjStart("o"));
        oBuilder.appendBinData("k", 3, BinDataGeneral, "abc");
        oBuilder.appendBinData("v", 4, BinDataGeneral, "defg");
        oBuilder.done();

        return bob.obj();
    }();

    auto entry = unittest::assertGet(DurableOplogEntry::parse(oplogBson));
    ASSERT_EQ(entry.getOpType(), repl::OpTypeEnum::kContainerInsert);
    ASSERT_EQ(entry.getNss(), nss);
    ASSERT_TRUE(entry.getContainer());
    ASSERT_EQ(*entry.getContainer(), ident);
}

TEST_F(OplogEntryTest, ContainerDeleteParse) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.coll");

    const std::string ident = "test_ident";

    const BSONObj oplogBson = [&] {
        BSONObjBuilder bob;
        bob.append("ts", Timestamp(1, 1));
        bob.append("t", 1LL);
        bob.append("op", "cd");
        bob.append("ns", nss.ns_forTest());
        bob.append("container", ident);
        bob.append("wall", Date_t());

        BSONObjBuilder oBuilder(bob.subobjStart("o"));
        oBuilder.appendBinData("k", 3, BinDataGeneral, "abc");
        oBuilder.done();

        return bob.obj();
    }();

    auto entry = unittest::assertGet(DurableOplogEntry::parse(oplogBson));
    ASSERT_EQ(entry.getOpType(), repl::OpTypeEnum::kContainerDelete);
    ASSERT_EQ(entry.getNss(), nss);
    ASSERT_TRUE(entry.getContainer());
    ASSERT_EQ(*entry.getContainer(), ident);
}

TEST_F(OplogEntryTest, ContainerUpdateParse) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.coll");

    const std::string ident = "test_ident";

    const BSONObj oplogBson = [&] {
        BSONObjBuilder bob;
        bob.append("ts", Timestamp(1, 1));
        bob.append("t", 1LL);
        bob.append("op", "cu");
        bob.append("ns", nss.ns_forTest());
        bob.append("container", ident);
        bob.append("wall", Date_t());

        BSONObjBuilder oBuilder(bob.subobjStart("o"));
        oBuilder.appendBinData("k", 3, BinDataGeneral, "abc");
        oBuilder.appendBinData("v", 4, BinDataGeneral, "defg");
        oBuilder.append("$v", 1LL);
        oBuilder.done();

        return bob.obj();
    }();

    auto entry = unittest::assertGet(DurableOplogEntry::parse(oplogBson));
    ASSERT_EQ(entry.getOpType(), repl::OpTypeEnum::kContainerUpdate);
    ASSERT_EQ(entry.getNss(), nss);
    ASSERT_TRUE(entry.getContainer());
    ASSERT_EQ(*entry.getContainer(), ident);
}

TEST_F(OplogEntryTest, ContainerOpMissingContainer) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.coll");

    const BSONObj oplogBson = [&] {
        BSONObjBuilder bob;
        bob.append("ts", Timestamp(1, 1));
        bob.append("t", 1LL);
        bob.append("op", "ci");
        bob.append("ns", nss.ns_forTest());
        bob.append("wall", Date_t());
        BSONObjBuilder oBuilder(bob.subobjStart("o"));
        oBuilder.appendBinData("k", 3, BinDataGeneral, "abc");
        oBuilder.appendBinData("v", 4, BinDataGeneral, "defg");
        oBuilder.done();

        return bob.obj();
    }();

    auto result = DurableOplogEntry::parse(oplogBson);
    ASSERT_EQ(result.getStatus().code(), 10704701);
}

TEST_F(OplogEntryTest, ContainerInsertORoundTripIntKey) {
    const auto rawO = BSON("k" << 42LL << "v" << BSONBinData("hello", 5, BinDataGeneral));

    const auto parsed =
        ContainerInsertOplogEntryO::parse(rawO, IDLParserContext("ContainerInsertOplogEntryO"));
    ASSERT_TRUE(parsed.getKey().isIntKey());
    ASSERT_EQ(parsed.getKey().getIntKey(), 42);
    ASSERT_EQ(parsed.getValue().value().data().size(), 5);

    const auto serialized = parsed.toBSON();
    ASSERT_BSONOBJ_EQ(rawO, serialized);
}

TEST_F(OplogEntryTest, ContainerInsertORoundTripByteKey) {
    const auto rawO = BSON("k" << BSONBinData("abc", 3, BinDataGeneral) << "v"
                               << BSONBinData("val", 3, BinDataGeneral));

    const auto parsed =
        ContainerInsertOplogEntryO::parse(rawO, IDLParserContext("ContainerInsertOplogEntryO"));
    ASSERT_FALSE(parsed.getKey().isIntKey());
    auto keySpan = parsed.getKey().getBytesKey();
    ASSERT_EQ(keySpan.size(), 3);
    ASSERT_EQ(0, std::memcmp(keySpan.data(), "abc", 3));

    const auto serialized = parsed.toBSON();
    ASSERT_BSONOBJ_EQ(rawO, serialized);
}

TEST_F(OplogEntryTest, ContainerUpdateORoundTripIntKey) {
    const auto rawO =
        BSON("k" << 7LL << "v" << BSONBinData("data", 4, BinDataGeneral) << "$v" << 1LL);

    const auto parsed =
        ContainerUpdateOplogEntryO::parse(rawO, IDLParserContext("ContainerUpdateOplogEntryO"));
    ASSERT_TRUE(parsed.getKey().isIntKey());
    ASSERT_EQ(parsed.getKey().getIntKey(), 7);
    ASSERT_EQ(parsed.getValue().data().size(), 4);
    ASSERT_EQ(parsed.getVersion(), 1);

    const auto serialized = parsed.toBSON();
    ASSERT_BSONOBJ_EQ(rawO, serialized);
}

TEST_F(OplogEntryTest, ContainerUpdateORoundTripByteKey) {
    const auto rawO = BSON("k" << BSONBinData("abc", 3, BinDataGeneral) << "v"
                               << BSONBinData("data", 4, BinDataGeneral) << "$v" << 1LL);

    const auto parsed =
        ContainerUpdateOplogEntryO::parse(rawO, IDLParserContext("ContainerUpdateOplogEntryO"));
    ASSERT_FALSE(parsed.getKey().isIntKey());
    auto keySpan = parsed.getKey().getBytesKey();
    ASSERT_EQ(keySpan.size(), 3);
    ASSERT_EQ(0, std::memcmp(keySpan.data(), "abc", 3));
    ASSERT_EQ(parsed.getVersion(), 1);

    const auto serialized = parsed.toBSON();
    ASSERT_BSONOBJ_EQ(rawO, serialized);
}

TEST_F(OplogEntryTest, ContainerDeleteORoundTripIntKey) {
    const auto rawO = BSON("k" << 99LL);

    const auto parsed =
        ContainerDeleteOplogEntryO::parse(rawO, IDLParserContext("ContainerDeleteOplogEntryO"));
    ASSERT_TRUE(parsed.getKey().isIntKey());
    ASSERT_EQ(parsed.getKey().getIntKey(), 99);

    const auto serialized = parsed.toBSON();
    ASSERT_BSONOBJ_EQ(rawO, serialized);
}

TEST_F(OplogEntryTest, ContainerDeleteORoundTripByteKey) {
    const auto rawO = BSON("k" << BSONBinData("xyz", 3, BinDataGeneral));

    const auto parsed =
        ContainerDeleteOplogEntryO::parse(rawO, IDLParserContext("ContainerDeleteOplogEntryO"));
    ASSERT_FALSE(parsed.getKey().isIntKey());
    auto keySpan = parsed.getKey().getBytesKey();
    ASSERT_EQ(keySpan.size(), 3);
    ASSERT_EQ(0, std::memcmp(keySpan.data(), "xyz", 3));

    const auto serialized = parsed.toBSON();
    ASSERT_BSONOBJ_EQ(rawO, serialized);
}

TEST_F(OplogEntryTest, ApplyOpsNotInSession) {
    UUID uuid(UUID::gen());
    const auto applyOpsBson =
        BSON("ts" << Timestamp(1, 1) << "t" << 1LL << "op"
                  << "c"
                  << "ns"
                  << "admin.$cmd"
                  << "wall" << Date_t() << "o"
                  << BSON("applyOps" << BSON_ARRAY(BSON("op" << "i"
                                                             << "ns" << nss.ns_forTest() << "ui"
                                                             << uuid << "o" << BSON("_id" << 1)))));
    auto applyOpsEntry = unittest::assertGet(OplogEntry::parse(applyOpsBson));
    ASSERT_TRUE(applyOpsEntry.isCommand());
    ASSERT_FALSE(applyOpsEntry.isInTransaction());
    ASSERT_TRUE(applyOpsEntry.isTerminalApplyOps());
    ASSERT_FALSE(applyOpsEntry.isSingleOplogEntryTransaction());
    ASSERT_FALSE(applyOpsEntry.isPartialTransaction());
    ASSERT_FALSE(applyOpsEntry.isEndOfLargeTransaction());
    ASSERT_FALSE(applyOpsEntry.applyOpsIsLinkedTransactionally());
    EXPECT_FALSE(applyOpsEntry.applyOpsIsMarkedRetryable());
}

TEST_F(OplogEntryTest, ApplyOpsSingleEntryTransaction) {
    UUID uuid(UUID::gen());
    auto sessionId = makeLogicalSessionIdForTest();
    const auto applyOpsBson =
        BSON("ts" << Timestamp(1, 1) << "t" << 1LL << "op"
                  << "c"
                  << "ns"
                  << "admin.$cmd"
                  << "wall" << Date_t() << "o"
                  << BSON("applyOps" << BSON_ARRAY(BSON("op" << "i"
                                                             << "ns" << nss.ns_forTest() << "ui"
                                                             << uuid << "o" << BSON("_id" << 1))))
                  << "lsid" << sessionId.toBSON() << "txnNumber" << TxnNumber(5) << "stmtId"
                  << StmtId(0) << "prevOpTime" << OpTime());
    auto applyOpsEntry = unittest::assertGet(OplogEntry::parse(applyOpsBson));
    ASSERT_TRUE(applyOpsEntry.isCommand());
    ASSERT_TRUE(applyOpsEntry.isInTransaction());
    ASSERT_TRUE(applyOpsEntry.isTerminalApplyOps());
    ASSERT_TRUE(applyOpsEntry.isSingleOplogEntryTransaction());
    ASSERT_FALSE(applyOpsEntry.isPartialTransaction());
    ASSERT_FALSE(applyOpsEntry.isEndOfLargeTransaction());
    ASSERT_TRUE(applyOpsEntry.applyOpsIsLinkedTransactionally());
    EXPECT_FALSE(applyOpsEntry.applyOpsIsMarkedRetryable());
}

TEST_F(OplogEntryTest, ApplyOpsStartMultiEntryTransaction) {
    UUID uuid(UUID::gen());
    auto sessionId = makeLogicalSessionIdForTest();
    const auto applyOpsBson =
        BSON("ts" << Timestamp(1, 1) << "t" << 1LL << "op"
                  << "c"
                  << "ns"
                  << "admin.$cmd"
                  << "wall" << Date_t() << "o"
                  << BSON("applyOps" << BSON_ARRAY(BSON("op" << "i"
                                                             << "ns" << nss.ns_forTest() << "ui"
                                                             << uuid << "o" << BSON("_id" << 1)))
                                     << "partialTxn" << true)
                  << "lsid" << sessionId.toBSON() << "txnNumber" << TxnNumber(5) << "stmtId"
                  << StmtId(0) << "prevOpTime" << OpTime());
    auto applyOpsEntry = unittest::assertGet(OplogEntry::parse(applyOpsBson));
    ASSERT_TRUE(applyOpsEntry.isCommand());
    ASSERT_TRUE(applyOpsEntry.isInTransaction());
    ASSERT_FALSE(applyOpsEntry.isTerminalApplyOps());
    ASSERT_FALSE(applyOpsEntry.isSingleOplogEntryTransaction());
    ASSERT_TRUE(applyOpsEntry.isPartialTransaction());
    ASSERT_FALSE(applyOpsEntry.isEndOfLargeTransaction());
    ASSERT_TRUE(applyOpsEntry.applyOpsIsLinkedTransactionally());
    EXPECT_FALSE(applyOpsEntry.applyOpsIsMarkedRetryable());
}

TEST_F(OplogEntryTest, ApplyOpsMiddleMultiEntryTransaction) {
    UUID uuid(UUID::gen());
    auto sessionId = makeLogicalSessionIdForTest();
    const auto applyOpsBson =
        BSON("ts" << Timestamp(1, 2) << "t" << 1LL << "op"
                  << "c"
                  << "ns"
                  << "admin.$cmd"
                  << "wall" << Date_t() << "o"
                  << BSON("applyOps" << BSON_ARRAY(BSON("op" << "i"
                                                             << "ns" << nss.ns_forTest() << "ui"
                                                             << uuid << "o" << BSON("_id" << 1)))
                                     << "partialTxn" << true)
                  << "lsid" << sessionId.toBSON() << "txnNumber" << TxnNumber(5) << "stmtId"
                  << StmtId(0) << "prevOpTime" << OpTime(Timestamp(1, 1), 1));
    auto applyOpsEntry = unittest::assertGet(OplogEntry::parse(applyOpsBson));
    ASSERT_TRUE(applyOpsEntry.isCommand());
    ASSERT_TRUE(applyOpsEntry.isInTransaction());
    ASSERT_FALSE(applyOpsEntry.isTerminalApplyOps());
    ASSERT_FALSE(applyOpsEntry.isSingleOplogEntryTransaction());
    ASSERT_TRUE(applyOpsEntry.isPartialTransaction());
    ASSERT_FALSE(applyOpsEntry.isEndOfLargeTransaction());
    ASSERT_TRUE(applyOpsEntry.applyOpsIsLinkedTransactionally());
    EXPECT_FALSE(applyOpsEntry.applyOpsIsMarkedRetryable());
}

TEST_F(OplogEntryTest, ApplyOpsEndMultiEntryTransaction) {
    UUID uuid(UUID::gen());
    auto sessionId = makeLogicalSessionIdForTest();
    const auto applyOpsBson =
        BSON("ts" << Timestamp(1, 2) << "t" << 1LL << "op"
                  << "c"
                  << "ns"
                  << "admin.$cmd"
                  << "wall" << Date_t() << "o"
                  << BSON("applyOps" << BSON_ARRAY(BSON("op" << "i"
                                                             << "ns" << nss.ns_forTest() << "ui"
                                                             << uuid << "o" << BSON("_id" << 1))))
                  << "lsid" << sessionId.toBSON() << "txnNumber" << TxnNumber(5) << "stmtId"
                  << StmtId(0) << "prevOpTime" << OpTime(Timestamp(1, 1), 1));
    auto applyOpsEntry = unittest::assertGet(OplogEntry::parse(applyOpsBson));
    ASSERT_TRUE(applyOpsEntry.isInTransaction());
    ASSERT_TRUE(applyOpsEntry.isCommand());
    ASSERT_TRUE(applyOpsEntry.isTerminalApplyOps());
    ASSERT_FALSE(applyOpsEntry.isSingleOplogEntryTransaction());
    ASSERT_FALSE(applyOpsEntry.isPartialTransaction());
    ASSERT_TRUE(applyOpsEntry.isEndOfLargeTransaction());
    ASSERT_TRUE(applyOpsEntry.applyOpsIsLinkedTransactionally());
    EXPECT_FALSE(applyOpsEntry.applyOpsIsMarkedRetryable());
}

TEST_F(OplogEntryTest, ApplyOpsFirstOrOnlyRetryableWrite) {
    UUID uuid(UUID::gen());
    auto sessionId = makeLogicalSessionIdForTest();
    const auto applyOpsBson =
        BSON("ts" << Timestamp(1, 1) << "t" << 1LL << "op"
                  << "c"
                  << "ns"
                  << "admin.$cmd"
                  << "wall" << Date_t() << "o"
                  << BSON("applyOps" << BSON_ARRAY(BSON("op" << "i"
                                                             << "ns" << nss.ns_forTest() << "ui"
                                                             << uuid << "o" << BSON("_id" << 1))))
                  << "lsid" << sessionId.toBSON() << "txnNumber" << TxnNumber(5) << "stmtId"
                  << StmtId(0) << "prevOpTime" << OpTime() << "multiOpType" << 1);
    auto applyOpsEntry = unittest::assertGet(OplogEntry::parse(applyOpsBson));
    ASSERT_FALSE(applyOpsEntry.isInTransaction());
    ASSERT_TRUE(applyOpsEntry.isCommand());
    ASSERT_TRUE(applyOpsEntry.isTerminalApplyOps());
    ASSERT_FALSE(applyOpsEntry.isSingleOplogEntryTransaction());
    ASSERT_FALSE(applyOpsEntry.isPartialTransaction());
    ASSERT_FALSE(applyOpsEntry.isEndOfLargeTransaction());
    ASSERT_FALSE(applyOpsEntry.applyOpsIsLinkedTransactionally());
    EXPECT_TRUE(applyOpsEntry.applyOpsIsMarkedRetryable());
}

TEST_F(OplogEntryTest, ApplyOpsSubsequentRetryableWrite) {
    UUID uuid(UUID::gen());
    auto sessionId = makeLogicalSessionIdForTest();
    const auto applyOpsBson =
        BSON("ts" << Timestamp(1, 2) << "t" << 1LL << "op"
                  << "c"
                  << "ns"
                  << "admin.$cmd"
                  << "wall" << Date_t() << "o"
                  << BSON("applyOps" << BSON_ARRAY(BSON("op" << "i"
                                                             << "ns" << nss.ns_forTest() << "ui"
                                                             << uuid << "o" << BSON("_id" << 1))))
                  << "lsid" << sessionId.toBSON() << "txnNumber" << TxnNumber(5) << "stmtId"
                  << StmtId(0) << "prevOpTime" << OpTime(Timestamp(1, 1), 1) << "multiOpType" << 1);
    auto applyOpsEntry = unittest::assertGet(OplogEntry::parse(applyOpsBson));
    ASSERT_TRUE(applyOpsEntry.isCommand());
    ASSERT_FALSE(applyOpsEntry.isInTransaction());
    // All retryable-write applyOps are "terminal", because that just means they can be applied
    // when we get them; we don't have to wait for a later oplog entry.
    ASSERT_TRUE(applyOpsEntry.isTerminalApplyOps());
    ASSERT_FALSE(applyOpsEntry.isSingleOplogEntryTransaction());
    ASSERT_FALSE(applyOpsEntry.isPartialTransaction());
    ASSERT_FALSE(applyOpsEntry.isEndOfLargeTransaction());
    ASSERT_FALSE(applyOpsEntry.applyOpsIsLinkedTransactionally());
    EXPECT_TRUE(applyOpsEntry.applyOpsIsMarkedRetryable());
}

TEST_F(OplogEntryTest, ApplyOpsIsMarkedRetryableAppliedAtomically) {
    UUID uuid(UUID::gen());
    auto sessionId = makeLogicalSessionIdForTest();
    const auto applyOpsBson =
        BSON("ts" << Timestamp(1, 1) << "t" << 1LL << "op"
                  << "c"
                  << "ns"
                  << "admin.$cmd"
                  << "wall" << Date_t() << "o"
                  << BSON("applyOps" << BSON_ARRAY(BSON("op" << "i"
                                                             << "ns" << nss.ns_forTest() << "ui"
                                                             << uuid << "o" << BSON("_id" << 1))))
                  << "lsid" << sessionId.toBSON() << "txnNumber" << TxnNumber(5) << "stmtId"
                  << StmtId(0) << "prevOpTime" << OpTime() << "multiOpType"
                  << static_cast<int>(MultiOplogEntryType::kApplyOpsAppliedAtomically));
    auto applyOpsEntry = unittest::assertGet(OplogEntry::parse(applyOpsBson));
    EXPECT_TRUE(applyOpsEntry.applyOpsIsMarkedRetryable());
}

TEST_F(OplogEntryTest, ApplyOpsIsMarkedRetryableAppliedAtomicallyWithPrevOpTime) {
    UUID uuid(UUID::gen());
    auto sessionId = makeLogicalSessionIdForTest();
    const auto applyOpsBson =
        BSON("ts" << Timestamp(1, 2) << "t" << 1LL << "op"
                  << "c"
                  << "ns"
                  << "admin.$cmd"
                  << "wall" << Date_t() << "o"
                  << BSON("applyOps" << BSON_ARRAY(BSON("op" << "i"
                                                             << "ns" << nss.ns_forTest() << "ui"
                                                             << uuid << "o" << BSON("_id" << 1))))
                  << "lsid" << sessionId.toBSON() << "txnNumber" << TxnNumber(5) << "stmtId"
                  << StmtId(0) << "prevOpTime" << OpTime(Timestamp(1, 1), 1) << "multiOpType"
                  << static_cast<int>(MultiOplogEntryType::kApplyOpsAppliedAtomically));
    auto applyOpsEntry = unittest::assertGet(OplogEntry::parse(applyOpsBson));
    EXPECT_TRUE(applyOpsEntry.applyOpsIsMarkedRetryable());
    EXPECT_TRUE(applyOpsEntry.applyOpsIsLinkedTransactionally());
}

TEST_F(OplogEntryTest, ApplyOpsIsMarkedRetryableExcludesInternalSessionForRetryableWrite) {
    UUID uuid(UUID::gen());
    // An internal-session-for-retryable-write lsid carries a txnNumber inside the
    // LogicalSessionId itself. Build one by appending the txnNumber field to the lsid BSON.
    auto baseSessionId = makeLogicalSessionIdForTest();
    BSONObjBuilder lsidBob;
    baseSessionId.serialize(&lsidBob);
    lsidBob.append("txnNumber", TxnNumber(0));
    const auto internalSessionLsid = lsidBob.obj();

    const auto applyOpsBson =
        BSON("ts" << Timestamp(1, 1) << "t" << 1LL << "op"
                  << "c"
                  << "ns"
                  << "admin.$cmd"
                  << "wall" << Date_t() << "o"
                  << BSON("applyOps" << BSON_ARRAY(BSON("op" << "i"
                                                             << "ns" << nss.ns_forTest() << "ui"
                                                             << uuid << "o" << BSON("_id" << 1))))
                  << "lsid" << internalSessionLsid << "txnNumber" << TxnNumber(5) << "stmtId"
                  << StmtId(0) << "prevOpTime" << OpTime());
    auto applyOpsEntry = unittest::assertGet(OplogEntry::parse(applyOpsBson));
    // applyOpsIsMarkedRetryable() only matches multiOpType-tagged entries; an internal-session
    // applyOps without a multiOpType tag is not "marked" even though it represents a retryable
    // write. Callers that want to cover both must compose the two predicates explicitly.
    EXPECT_FALSE(applyOpsEntry.applyOpsIsMarkedRetryable());
    ASSERT_TRUE(applyOpsEntry.getSessionId().has_value());
    EXPECT_TRUE(isInternalSessionForRetryableWrite(*applyOpsEntry.getSessionId()));
}

TEST_F(OplogEntryTest, ApplyOpsIsMarkedRetryableMultiDocTxnIsNotMarked) {
    UUID uuid(UUID::gen());
    auto sessionId = makeLogicalSessionIdForTest();
    // End of a multi-entry transaction: non-null prevOpTime links to a prior applyOps entry.
    const auto applyOpsBson =
        BSON("ts" << Timestamp(1, 2) << "t" << 1LL << "op"
                  << "c"
                  << "ns"
                  << "admin.$cmd"
                  << "wall" << Date_t() << "o"
                  << BSON("applyOps" << BSON_ARRAY(BSON("op" << "i"
                                                             << "ns" << nss.ns_forTest() << "ui"
                                                             << uuid << "o" << BSON("_id" << 1))))
                  << "lsid" << sessionId.toBSON() << "txnNumber" << TxnNumber(5) << "stmtId"
                  << StmtId(0) << "prevOpTime" << OpTime(Timestamp(1, 1), 1));
    auto applyOpsEntry = unittest::assertGet(OplogEntry::parse(applyOpsBson));
    EXPECT_FALSE(applyOpsEntry.applyOpsIsMarkedRetryable());
}

TEST_F(OplogEntryTest, ApplyOpsIsMarkedRetryableNotInSessionIsNotMarked) {
    UUID uuid(UUID::gen());
    const auto applyOpsBson =
        BSON("ts" << Timestamp(1, 1) << "t" << 1LL << "op"
                  << "c"
                  << "ns"
                  << "admin.$cmd"
                  << "wall" << Date_t() << "o"
                  << BSON("applyOps" << BSON_ARRAY(BSON("op" << "i"
                                                             << "ns" << nss.ns_forTest() << "ui"
                                                             << uuid << "o" << BSON("_id" << 1)))));
    auto applyOpsEntry = unittest::assertGet(OplogEntry::parse(applyOpsBson));
    EXPECT_FALSE(applyOpsEntry.applyOpsIsMarkedRetryable());
}

TEST_F(OplogEntryTest, ApplyOpsIsMarkedRetryableNonApplyOpsWithMultiOpTypeIsNotMarked) {
    UUID uuid(UUID::gen());
    const auto insertBson =
        BSON("ts" << Timestamp(1, 1) << "t" << 1LL << "op"
                  << "i"
                  << "ns" << nss.ns_forTest() << "ui" << uuid << "wall" << Date_t() << "o"
                  << BSON("_id" << 1) << "multiOpType"
                  << static_cast<int>(MultiOplogEntryType::kApplyOpsAppliedSeparately));
    auto insertEntry = unittest::assertGet(OplogEntry::parse(insertBson));
    EXPECT_FALSE(insertEntry.applyOpsIsMarkedRetryable());
}

TEST_F(OplogEntryTest, ApplyOpsAppliedAtomicallyIsNotTransaction) {
    UUID uuid(UUID::gen());
    auto sessionId = makeLogicalSessionIdForTest();
    // Null prevOpTime (single entry).
    {
        const auto applyOpsBson = BSON(
            "ts" << Timestamp(1, 1) << "t" << 1LL << "op"
                 << "c"
                 << "ns"
                 << "admin.$cmd"
                 << "wall" << Date_t() << "o"
                 << BSON("applyOps" << BSON_ARRAY(BSON("op" << "i"
                                                            << "ns" << nss.ns_forTest() << "ui"
                                                            << uuid << "o" << BSON("_id" << 1))))
                 << "lsid" << sessionId.toBSON() << "txnNumber" << TxnNumber(5) << "stmtId"
                 << StmtId(0) << "prevOpTime" << OpTime() << "multiOpType"
                 << static_cast<int>(MultiOplogEntryType::kApplyOpsAppliedAtomically));
        auto entry = unittest::assertGet(OplogEntry::parse(applyOpsBson));
        ASSERT_TRUE(entry.isCommand());
        ASSERT_FALSE(entry.isInTransaction());
        ASSERT_TRUE(entry.isTerminalApplyOps());
        ASSERT_FALSE(entry.isSingleOplogEntryTransaction());
        ASSERT_FALSE(entry.isPartialTransaction());
        ASSERT_FALSE(entry.isEndOfLargeTransaction());
        ASSERT_TRUE(entry.applyOpsIsLinkedTransactionally());
        EXPECT_TRUE(entry.applyOpsIsMarkedRetryable());
    }

    // Non-null prevOpTime (chained entry in an oversized batch).
    {
        const auto applyOpsBson = BSON(
            "ts" << Timestamp(1, 2) << "t" << 1LL << "op"
                 << "c"
                 << "ns"
                 << "admin.$cmd"
                 << "wall" << Date_t() << "o"
                 << BSON("applyOps" << BSON_ARRAY(BSON("op" << "i"
                                                            << "ns" << nss.ns_forTest() << "ui"
                                                            << uuid << "o" << BSON("_id" << 1))))
                 << "lsid" << sessionId.toBSON() << "txnNumber" << TxnNumber(5) << "stmtId"
                 << StmtId(0) << "prevOpTime" << OpTime(Timestamp(1, 1), 1) << "multiOpType"
                 << static_cast<int>(MultiOplogEntryType::kApplyOpsAppliedAtomically));
        auto entry = unittest::assertGet(OplogEntry::parse(applyOpsBson));
        ASSERT_TRUE(entry.isCommand());
        ASSERT_FALSE(entry.isInTransaction());
        ASSERT_TRUE(entry.isTerminalApplyOps());
        ASSERT_FALSE(entry.isSingleOplogEntryTransaction());
        ASSERT_FALSE(entry.isPartialTransaction());
        ASSERT_FALSE(entry.isEndOfLargeTransaction());
        ASSERT_TRUE(entry.applyOpsIsLinkedTransactionally());
        EXPECT_TRUE(entry.applyOpsIsMarkedRetryable());
    }
}

TEST_F(OplogEntryTest, OpTimeBaseNonStrictParsing) {
    const BSONObj oplogEntryExtraField = BSON("ts" << Timestamp(0, 0) << "t" << 0LL << "op"
                                                   << "c"
                                                   << "ns" << nss.ns_forTest() << "wall" << Date_t()
                                                   << "o" << BSON("_id" << 1) << "extraField" << 3);

    // OpTimeBase should be successfully created from an OplogEntry, even though it has
    // extraneous fields.
    (void)OpTimeBase::parse(oplogEntryExtraField, IDLParserContext("OpTimeBase"));

    // OplogEntryBase should still use strict parsing and throw an error when it has extraneous
    // fields.
    ASSERT_THROWS_CODE(
        OplogEntryBase::parse(oplogEntryExtraField, IDLParserContext("OplogEntryBase")),
        AssertionException,
        40415);

    const BSONObj oplogEntryMissingTimestamp =
        BSON("t" << 0LL << "op"
                 << "c"
                 << "ns" << nss.ns_forTest() << "wall" << Date_t() << "o" << BSON("_id" << 1));

    // When an OplogEntryBase is created with a missing required field in a chained struct, it
    // should throw an exception.
    ASSERT_THROWS_CODE(
        OplogEntryBase::parse(oplogEntryMissingTimestamp, IDLParserContext("OplogEntryBase")),
        AssertionException,
        ErrorCodes::IDLFailedToParse);
}

TEST_F(OplogEntryTest, InsertIncludesTidField) {
    unittest::ServerParameterGuard multitenancyController("multitenancySupport", true);
    unittest::ServerParameterGuard featureFlagController("featureFlagRequireTenantID", true);
    const BSONObj doc = BSON("_id" << docId << "a" << 5);
    TenantId tid(OID::gen());
    NamespaceString nss = NamespaceString::createNamespaceString_forTest(tid, "foo", "bar");
    const auto entry = makeInsertDocumentOplogEntry(entryOpTime, nss, doc);

    ASSERT(entry.getTid());
    ASSERT_EQ(*entry.getTid(), tid);
    ASSERT_EQ(entry.getNss(), nss);
    ASSERT_BSONOBJ_EQ(entry.getIdElement().wrap("_id"), BSON("_id" << docId));
    ASSERT_BSONOBJ_EQ(entry.getOperationToApply(), doc);
}

TEST_F(OplogEntryTest, ParseMutableOplogEntryIncludesTidField) {
    unittest::ServerParameterGuard multitenancyController("multitenancySupport", true);
    unittest::ServerParameterGuard featureFlagController("featureFlagRequireTenantID", true);

    const TenantId tid(OID::gen());

    const NamespaceString nssWithTid =
        NamespaceString::createNamespaceString_forTest(tid, nss.ns_forTest());

    const BSONObj oplogBson = [&] {
        BSONObjBuilder bob;
        bob.append("ts", Timestamp(0, 0));
        bob.append("t", 0LL);
        bob.append("op", "c");
        tid.serializeToBSON("tid", &bob);
        bob.append("ns", nssWithTid.ns_forTest());
        bob.append("wall", Date_t());
        BSONObjBuilder{bob.subobjStart("o")}.append("_id", 1);
        return bob.obj();
    }();

    auto oplogEntry = unittest::assertGet(MutableOplogEntry::parse(oplogBson));
    ASSERT(oplogEntry.getTid());
    ASSERT_EQ(oplogEntry.getTid(), tid);
    ASSERT_EQ(oplogEntry.getNss(), nssWithTid);
}

TEST_F(OplogEntryTest, ParseDurableOplogEntryIncludesTidField) {
    unittest::ServerParameterGuard multitenancyController("multitenancySupport", true);
    unittest::ServerParameterGuard featureFlagController("featureFlagRequireTenantID", true);

    const TenantId tid(OID::gen());
    const NamespaceString nssWithTid =
        NamespaceString::createNamespaceString_forTest(tid, nss.ns_forTest());

    const BSONObj oplogBson = [&] {
        BSONObjBuilder bob;
        bob.append("ts", Timestamp(0, 0));
        bob.append("t", 0LL);
        bob.append("op", "i");
        tid.serializeToBSON("tid", &bob);
        bob.append("ns", nssWithTid.ns_forTest());
        bob.append("wall", Date_t());
        BSONObjBuilder{bob.subobjStart("o")}.append("_id", 1).append("data", "x");
        BSONObjBuilder{bob.subobjStart("o2")}.append("_id", 1);
        return bob.obj();
    }();

    auto oplogEntry = unittest::assertGet(DurableOplogEntry::parse(oplogBson));
    ASSERT(oplogEntry.getTid());
    ASSERT_EQ(oplogEntry.getTid(), tid);
    ASSERT_EQ(oplogEntry.getNss(), nssWithTid);
}

TEST_F(OplogEntryTest, ParseReplOperationIncludesTidField) {
    unittest::ServerParameterGuard multitenancyController("multitenancySupport", true);
    unittest::ServerParameterGuard featureFlagController("featureFlagRequireTenantID", true);

    UUID uuid(UUID::gen());
    TenantId tid(OID::gen());
    NamespaceString nssWithTid =
        NamespaceString::createNamespaceString_forTest(tid, nss.ns_forTest());

    auto op = repl::DurableOplogEntry::makeInsertOperation(
        nssWithTid,
        uuid,
        BSONObjBuilder{}.append("_id", 1).append("data", "x").obj(),
        BSONObjBuilder{}.append("_id", 1).obj());
    BSONObj oplogBson = op.toBSON();

    const auto vts = auth::ValidatedTenancyScopeFactory::create(
        tid,
        auth::ValidatedTenancyScope::TenantProtocol::kDefault,
        auth::ValidatedTenancyScopeFactory::TenantForTestingTag{});
    auto replOp = ReplOperation::parse(
        oplogBson,
        IDLParserContext("ReplOperation", vts, tid, SerializationContext::stateDefault()));
    ASSERT(replOp.getTid());
    ASSERT_EQ(replOp.getTid(), tid);
    ASSERT_EQ(replOp.getNss(), nssWithTid);
}

TEST_F(OplogEntryTest, ConvertMutableOplogEntryToReplOperation) {
    // Required by setTid to take effect
    unittest::ServerParameterGuard featureFlagController("featureFlagRequireTenantID", true);
    unittest::ServerParameterGuard multitenancySupportController("multitenancySupport", true);
    auto tid = TenantId(OID::gen());
    auto nssWithTid = NamespaceString::createNamespaceString_forTest(tid, nss.ns_forTest());
    auto opType = repl::OpTypeEnum::kCommand;
    auto uuid = UUID::gen();
    std::vector<StmtId> stmtIds{StmtId(0), StmtId(1), StmtId(2)};
    const auto doc = BSON("x" << 1);
    // (Generic FCV reference): used for testing, should exist across LTS binary versions
    VersionContext vCtx{multiversion::GenericFCV::kLastLTS};

    MutableOplogEntry entry;
    entry.setTid(tid);
    entry.setNss(nssWithTid);
    entry.setTimestamp(Timestamp(1, 1));    // only exists in OplogEntryBase
    entry.setWallClockTime(Date_t::now());  // only exists in OplogEntryBase
    entry.setTerm(1);                       // only exists in OplogEntryBase
    entry.setUuid(uuid);
    entry.setOpType(opType);
    entry.setObject(doc);
    entry.setStatementIds(stmtIds);
    entry.setVersionContext(vCtx);

    auto replOp = entry.toReplOperation();

    ASSERT_EQ(replOp.getTid(), tid);
    ASSERT_EQ(replOp.getTid(), entry.getTid());
    ASSERT_EQ(replOp.getUuid(), uuid);
    ASSERT_EQ(replOp.getUuid(), entry.getUuid());
    ASSERT_EQ(replOp.getOpType(), opType);
    ASSERT_EQ(replOp.getOpType(), entry.getOpType());
    ASSERT_EQ(replOp.getNss(), nssWithTid);
    ASSERT_EQ(replOp.getNss(), entry.getNss());
    ASSERT_FALSE(replOp.getFromMigrate());
    ASSERT_EQ(replOp.getFromMigrate(), entry.getFromMigrate());
    ASSERT_BSONOBJ_EQ(replOp.getObject(), doc);
    ASSERT_BSONOBJ_EQ(replOp.getObject(), entry.getObject());
    ASSERT_EQ(replOp.getStatementIds().size(), stmtIds.size());
    ASSERT_EQ(replOp.getStatementIds().size(), entry.getStatementIds().size());
    ASSERT_THAT(replOp.getStatementIds(), unittest::match::Eq(stmtIds));
    ASSERT_THAT(replOp.getStatementIds(), unittest::match::Eq(entry.getStatementIds()));
    ASSERT_EQ(replOp.getVersionContext(), vCtx);
    ASSERT_EQ(replOp.getVersionContext(), entry.getVersionContext());

    // While overwhelmingly set to false, a few sharding scenarios
    // set 'fromMigrate' to true. Therefore, testing it.
    entry.setFromMigrateIfTrue(true);
    auto replOp2 = entry.toReplOperation();
    ASSERT_EQ(replOp2.getFromMigrate(), entry.getFromMigrate());

    // Tests when 'checkExistenceForDiffInsert' is set to true.
    entry.setCheckExistenceForDiffInsert();
    auto replOp3 = entry.toReplOperation();
    ASSERT_EQ(replOp3.getCheckExistenceForDiffInsert(), entry.getCheckExistenceForDiffInsert());
}

TEST_F(OplogEntryTest, StatementIDParseAndSerialization) {
    UnorderedFieldsBSONObjComparator bsonCompare;
    const BSONObj oplogEntryWithNoStmtId =
        BSON("op" << "c"
                  << "ns" << nss.ns_forTest() << "o" << BSON("_id" << 1) << "v" << 2 << "ts"
                  << Timestamp(0, 0) << "t" << 0LL << "wall" << Date_t());

    auto oplogEntryBaseNoStmtId =
        OplogEntryBase::parse(oplogEntryWithNoStmtId, IDLParserContext("OplogEntry"));
    ASSERT_TRUE(oplogEntryBaseNoStmtId.getStatementIds().empty());
    auto rtOplogEntryWithNoStmtId = oplogEntryBaseNoStmtId.toBSON();
    ASSERT_EQ(bsonCompare.compare(oplogEntryWithNoStmtId, rtOplogEntryWithNoStmtId), 0)
        << "Did not round trip: " << oplogEntryWithNoStmtId << " should be equal to "
        << rtOplogEntryWithNoStmtId;

    const BSONObj oplogEntryWithOneStmtId =
        BSON("op" << "c"
                  << "ns" << nss.ns_forTest() << "o" << BSON("_id" << 1) << "v" << 2 << "ts"
                  << Timestamp(0, 0) << "t" << 0LL << "wall" << Date_t() << "stmtId" << 99);
    auto oplogEntryBaseOneStmtId =
        OplogEntryBase::parse(oplogEntryWithOneStmtId, IDLParserContext("OplogEntry"));
    ASSERT_EQ(oplogEntryBaseOneStmtId.getStatementIds(), std::vector<StmtId>{99});
    auto rtOplogEntryWithOneStmtId = oplogEntryBaseOneStmtId.toBSON();
    ASSERT_EQ(bsonCompare.compare(oplogEntryWithOneStmtId, rtOplogEntryWithOneStmtId), 0)
        << "Did not round trip: " << oplogEntryWithOneStmtId << " should be equal to "
        << rtOplogEntryWithOneStmtId;
    // Statement id should be NumberInt, not NumberLong or some other numeric.
    ASSERT_EQ(rtOplogEntryWithOneStmtId["stmtId"].type(), BSONType::numberInt);

    const BSONObj oplogEntryWithMultiStmtId =
        BSON("op" << "c"
                  << "ns" << nss.ns_forTest() << "o" << BSON("_id" << 1) << "v" << 2 << "ts"
                  << Timestamp(0, 0) << "t" << 0LL << "wall" << Date_t() << "stmtId"
                  << BSON_ARRAY(101 << 102 << 103));
    auto oplogEntryBaseMultiStmtId =
        OplogEntryBase::parse(oplogEntryWithMultiStmtId, IDLParserContext("OplogEntry"));
    ASSERT_EQ(oplogEntryBaseMultiStmtId.getStatementIds(), (std::vector<StmtId>{101, 102, 103}));
    auto rtOplogEntryWithMultiStmtId = oplogEntryBaseMultiStmtId.toBSON();
    ASSERT_EQ(bsonCompare.compare(oplogEntryWithMultiStmtId, rtOplogEntryWithMultiStmtId), 0)
        << "Did not round trip: " << oplogEntryWithMultiStmtId << " should be equal to "
        << rtOplogEntryWithMultiStmtId;
    // Array entries should be NumberInt, not NumberLong or some other numeric.
    ASSERT_EQ(rtOplogEntryWithMultiStmtId["stmtId"]["0"].type(), BSONType::numberInt);

    // A non-canonical entry with an empty stmtId array.
    const BSONObj oplogEntryWithEmptyStmtId = BSON(
        "op" << "c"
             << "ns" << nss.ns_forTest() << "o" << BSON("_id" << 1) << "v" << 2 << "ts"
             << Timestamp(0, 0) << "t" << 0LL << "wall" << Date_t() << "stmtId" << BSONArray());

    auto oplogEntryBaseEmptyStmtId =
        OplogEntryBase::parse(oplogEntryWithEmptyStmtId, IDLParserContext("OplogEntry"));
    ASSERT_TRUE(oplogEntryBaseEmptyStmtId.getStatementIds().empty());
    auto rtOplogEntryWithEmptyStmtId = oplogEntryBaseEmptyStmtId.toBSON();
    // This round-trips to the canonical version with no statement ID.
    ASSERT_EQ(bsonCompare.compare(oplogEntryWithNoStmtId, rtOplogEntryWithEmptyStmtId), 0)
        << "Did not round trip: " << oplogEntryWithNoStmtId << " should be equal to "
        << rtOplogEntryWithEmptyStmtId;

    // A non-canonical entry with a singleton stmtId array.
    const BSONObj oplogEntryWithSingletonStmtId = BSON(
        "op" << "c"
             << "ns" << nss.ns_forTest() << "o" << BSON("_id" << 1) << "v" << 2 << "ts"
             << Timestamp(0, 0) << "t" << 0LL << "wall" << Date_t() << "stmtId" << BSON_ARRAY(99));

    auto oplogEntryBaseSingletonStmtId =
        OplogEntryBase::parse(oplogEntryWithSingletonStmtId, IDLParserContext("OplogEntry"));
    ASSERT_EQ(oplogEntryBaseSingletonStmtId.getStatementIds(), std::vector<StmtId>{99});
    auto rtOplogEntryWithSingletonStmtId = oplogEntryBaseSingletonStmtId.toBSON();
    // This round-trips to the canonical version with a non-array statement ID.
    ASSERT_EQ(bsonCompare.compare(oplogEntryWithOneStmtId, rtOplogEntryWithSingletonStmtId), 0)
        << "Did not round trip: " << oplogEntryWithNoStmtId << " should be equal to "
        << rtOplogEntryWithSingletonStmtId;
}

TEST(OplogEntryParserTest, ParseOpTimeSuccess) {
    repl::OpTime opTime{Timestamp{2}, 1};
    auto const oplogEntry = opTime.toBSON();
    OplogEntryParserNonStrict parser{oplogEntry};
    ASSERT_EQ(opTime, parser.getOpTime()) << oplogEntry.toString();
}

TEST(OplogEntryParserTest, ParseOpTimeFailure) {
    auto const oplogEntry = BSON("a" << 1);
    OplogEntryParserNonStrict parser{oplogEntry};
    ASSERT_THROWS_CODE_AND_WHAT(parser.getOpTime(),
                                AssertionException,
                                ErrorCodes::IDLFailedToParse,
                                "Failed to parse opTime :: caused by :: "
                                "BSON field 'OpTimeBase.ts' is missing but a required field");
}

TEST(OplogEntryParserTest, ParseOpTypeSuccess) {
    auto const oplogEntry =
        BSON(OplogEntry::kOpTypeFieldName << idl::serialize(repl::OpTypeEnum::kDelete));
    OplogEntryParserNonStrict parser{oplogEntry};
    ASSERT_EQ(repl::OpTypeEnum::kDelete, parser.getOpType());
}

TEST(OplogEntryParserTest, ParseOpTypeFailure) {
    {
        auto const oplogEntry = BSON(OplogEntry::kOpTypeFieldName << "zz");
        OplogEntryParserNonStrict parser{oplogEntry};
        ASSERT_THROWS_CODE_AND_WHAT(
            parser.getOpType(),
            AssertionException,
            ErrorCodes::BadValue,
            "Enumeration value 'zz' for field 'ChangeStreamEntry.op' is not a valid value.");
    }
    {
        auto const oplogEntry = BSON(OplogEntry::kOpTypeFieldName << 1);
        OplogEntryParserNonStrict parser{oplogEntry};
        ASSERT_THROWS_CODE_AND_WHAT(parser.getOpType(),
                                    AssertionException,
                                    8881100,
                                    "Invalid 'op' field type (expected String)");
    }
}

TEST(OplogEntryParserTest, ParseObjectSuccess) {
    auto const objectFieldValue = BSON("a" << 1);
    auto const oplogEntry = BSON(OplogEntry::kObjectFieldName << objectFieldValue);
    OplogEntryParserNonStrict parser{oplogEntry};
    ASSERT_BSONOBJ_BINARY_EQ(objectFieldValue, parser.getObject());
}

TEST(OplogEntryParserTest, ParseObjectFailure) {
    {
        auto const oplogEntry = BSON(OplogEntry::kObjectFieldName << "string");
        OplogEntryParserNonStrict parser{oplogEntry};
        ASSERT_THROWS_CODE_AND_WHAT(parser.getObject(),
                                    AssertionException,
                                    8881101,
                                    "Invalid 'o' field type (expected Object)");
    }
    {
        auto const oplogEntry = BSON("a" << 1);
        OplogEntryParserNonStrict parser{oplogEntry};
        ASSERT_THROWS_CODE_AND_WHAT(parser.getObject(),
                                    AssertionException,
                                    8881101,
                                    "Invalid 'o' field type (expected Object)");
    }
}

#define ASSERT_BSONOBJ_VECTOR_EQ(a, b)            \
    do {                                          \
        ASSERT_EQ((a).size(), (b).size());        \
        for (size_t i = 0; i < (a).size(); ++i) { \
            ASSERT_BSONOBJ_EQ((a)[i], (b)[i]);    \
        }                                         \
    } while (0)

TEST_F(OplogEntryTest, ParseValidIndexBuildOplogEntry) {
    const std::string ns = "test.coll";
    const auto nss = NamespaceString::createNamespaceString_forTest(ns);
    const UUID indexBuildUUID = UUID::gen();
    const std::vector<BSONObj> indexSpecs = {
        BSON("v" << 2 << "key" << BSON("x" << 1) << "name"
                 << "x_1"),
        BSON("v" << 2 << "key" << BSON("y" << 1) << "name"
                 << "y_1"),
    };
    const std::vector<std::string> indexNames = {"x_1", "y_1"};
    const std::vector<BSONObj> o2Indexes = {BSON("indexIdent" << "index-0"),
                                            BSON("indexIdent" << "index-1")};

    auto uuid = UUID::gen();

    {
        const auto o = BSON("startIndexBuild" << ns << "indexBuildUUID" << indexBuildUUID
                                              << "indexes" << indexSpecs);
        const auto o2 = BSON("indexes" << o2Indexes);

        const auto entry = makeCommandOplogEntry(entryOpTime, nss, o, o2, uuid);
        auto parsed = unittest::assertGet(IndexBuildOplogEntry::parse(_opCtx.get(), entry));
        ASSERT_EQ(parsed.collUUID, uuid);
        ASSERT_EQ(parsed.commandType, OplogEntry::CommandType::kStartIndexBuild);
        ASSERT_EQ(parsed.commandName, "startIndexBuild");
        ASSERT_EQ(parsed.indexBuildMethod, IndexBuildMethodEnum::kHybrid);
        ASSERT_EQ(parsed.indexes.size(), 2);
        ASSERT_EQ(toIndexNames(parsed.indexes), indexNames);
        ASSERT_BSONOBJ_VECTOR_EQ(toIndexSpecs(parsed.indexes), indexSpecs);
        auto storageEngine = _opCtx->getServiceContext()->getStorageEngine();
        const auto& indexIdentUniqueTag0 =
            storageEngine->getIndexIdentUniqueTag(parsed.indexes[0].indexIdent, nss.dbName());
        const auto& indexIdentUniqueTag1 =
            storageEngine->getIndexIdentUniqueTag(parsed.indexes[1].indexIdent, nss.dbName());
        ASSERT_EQ(indexIdentUniqueTag0, o2Indexes[0].getField("indexIdent").str());
        ASSERT_EQ(indexIdentUniqueTag1, o2Indexes[1].getField("indexIdent").str());
        ASSERT_FALSE(parsed.cause);
    }

    {
        const auto o = BSON("startIndexBuild" << ns << "indexBuildUUID" << indexBuildUUID
                                              << "indexes" << indexSpecs);
        const auto o2 = BSON(
            "indexes" << BSON_ARRAY(
                BSON("indexIdent" << "index-0" << "internalIdents"
                                  << BSON("sorterIdent" << "internal-sorter-0"
                                                        << "sideWritesIdent"
                                                        << "internal-sideWrites-0"
                                                        << "skippedRecordsIdent"
                                                        << "internal-skippedRecords-0"
                                                        << "constraintViolationsIdent"
                                                        << "internal-constraintViolations-0"))
                << BSON("indexIdent" << "index-1" << "internalIdents"
                                     << BSON("sorterIdent" << "internal-sorter-1"
                                                           << "sideWritesIdent"
                                                           << "internal-sideWrites-1"
                                                           << "skippedRecordsIdent"
                                                           << "internal-skippedRecords-1"
                                                           << "constraintViolationsIdent"
                                                           << "internal-constraintViolations-1"))));

        const auto entry = makeCommandOplogEntry(entryOpTime, nss, o, o2, uuid);
        unittest::ServerParameterGuard primaryDrivenIndexBuildsEnabled(
            "featureFlagPrimaryDrivenIndexBuilds", true);
        auto parsed = unittest::assertGet(IndexBuildOplogEntry::parse(_opCtx.get(), entry));
        EXPECT_EQ(parsed.indexBuildMethod, IndexBuildMethodEnum::kPrimaryDriven);
        ASSERT_EQ(parsed.indexes.size(), 2);
        ASSERT_TRUE(parsed.indexes[0].sorterIdent);
        ASSERT_TRUE(parsed.indexes[0].sideWritesIdent);
        ASSERT_TRUE(parsed.indexes[0].skippedRecordsIdent);
        ASSERT_TRUE(parsed.indexes[0].constraintViolationsIdent);
        ASSERT_TRUE(parsed.indexes[1].sorterIdent);
        EXPECT_EQ(*parsed.indexes[0].sorterIdent, "internal-sorter-0");
        EXPECT_EQ(*parsed.indexes[0].sideWritesIdent, "internal-sideWrites-0");
        EXPECT_EQ(*parsed.indexes[0].skippedRecordsIdent, "internal-skippedRecords-0");
        EXPECT_EQ(*parsed.indexes[0].constraintViolationsIdent, "internal-constraintViolations-0");
        EXPECT_EQ(*parsed.indexes[1].sorterIdent, "internal-sorter-1");
    }

    {
        const auto singleIndexSpecs =
            BSON_ARRAY(BSON("v" << 2 << "key" << BSON("x" << 1) << "name" << "x_1"));
        const auto o = BSON("startIndexBuild" << ns << "indexBuildUUID" << indexBuildUUID
                                              << "indexes" << singleIndexSpecs);
        const auto o2 =
            BSON("indexes" << BSON_ARRAY(
                     BSON("indexIdent" << "index-0" << "internalIdents"
                                       << BSON("sorterIdent" << "internal-sorter-0"
                                                             << "sideWritesIdent"
                                                             << "internal-sideWrites-0"
                                                             << "skippedRecordsIdent"
                                                             << "internal-skippedRecords-0"))));

        const auto entry = makeCommandOplogEntry(entryOpTime, nss, o, o2, uuid);
        unittest::ServerParameterGuard primaryDrivenIndexBuildsEnabled(
            "featureFlagPrimaryDrivenIndexBuilds", true);
        auto parsed = unittest::assertGet(IndexBuildOplogEntry::parse(_opCtx.get(), entry));
        EXPECT_EQ(parsed.indexBuildMethod, IndexBuildMethodEnum::kPrimaryDriven);
        ASSERT_EQ(parsed.indexes.size(), 1);
        ASSERT_TRUE(parsed.indexes[0].sorterIdent);
        ASSERT_TRUE(parsed.indexes[0].sideWritesIdent);
        ASSERT_TRUE(parsed.indexes[0].skippedRecordsIdent);
        EXPECT_EQ(*parsed.indexes[0].sorterIdent, "internal-sorter-0");
        EXPECT_EQ(*parsed.indexes[0].sideWritesIdent, "internal-sideWrites-0");
        EXPECT_EQ(*parsed.indexes[0].skippedRecordsIdent, "internal-skippedRecords-0");
        EXPECT_FALSE(parsed.indexes[0].constraintViolationsIdent);
        EXPECT_FALSE(parsed.indexBuildIdent);
    }

    // startIndexBuild o2 with a indexBuildIdent is parsed onto the
    // IndexBuildOplogEntry::indexBuildIdent.
    {
        const auto multiIndexSpecs =
            BSON_ARRAY(BSON("v" << 2 << "key" << BSON("x" << 1) << "name" << "x_1")
                       << BSON("v" << 2 << "key" << BSON("y" << 1) << "name" << "y_1"));
        const auto o = BSON("startIndexBuild" << ns << "indexBuildUUID" << indexBuildUUID
                                              << "indexes" << multiIndexSpecs);
        const auto expectedIdent = mongo::ident::generateNewIndexBuildIdent(indexBuildUUID);
        const auto o2 = BSON(
            "indexes" << BSON_ARRAY(BSON("indexIdent"
                                         << "index-0" << "internalIdents"
                                         << BSON("sorterIdent" << "internal-sorter-0"
                                                               << "sideWritesIdent"
                                                               << "internal-sideWrites-0"
                                                               << "skippedRecordsIdent"
                                                               << "internal-skippedRecords-0"))
                                    << BSON("indexIdent"
                                            << "index-1" << "internalIdents"
                                            << BSON("sorterIdent" << "internal-sorter-1"
                                                                  << "sideWritesIdent"
                                                                  << "internal-sideWrites-1"
                                                                  << "skippedRecordsIdent"
                                                                  << "internal-skippedRecords-1")))
                      << "indexBuildIdent" << expectedIdent);

        const auto entry = makeCommandOplogEntry(entryOpTime, nss, o, o2, uuid);
        unittest::ServerParameterGuard primaryDrivenIndexBuildsEnabled(
            "featureFlagPrimaryDrivenIndexBuilds", true);
        unittest::ServerParameterGuard resumablePrimaryDrivenIndexBuildsEnabled(
            "featureFlagResumablePrimaryDrivenIndexBuilds", true);
        auto parsed = unittest::assertGet(IndexBuildOplogEntry::parse(_opCtx.get(), entry));
        ASSERT_EQ(parsed.indexes.size(), 2);
        ASSERT_TRUE(parsed.indexBuildIdent);
        EXPECT_EQ(*parsed.indexBuildIdent, expectedIdent);
    }

    // Parsing rejects a indexBuildIdent that is not a valid internal ident (fails
    // isValidIdent).
    {
        const auto o = BSON("startIndexBuild" << ns << "indexBuildUUID" << indexBuildUUID
                                              << "indexes" << indexSpecs);
        const auto o2 = BSON(
            "indexes" << BSON_ARRAY(
                             BSON("indexIdent"
                                  << "index-0" << "internalIdents"
                                  << BSON("sorterIdent" << "internal-sorter-0" << "sideWritesIdent"
                                                        << "internal-sideWrites-0"
                                                        << "skippedRecordsIdent"
                                                        << "internal-skippedRecords-0"))
                             << BSON("indexIdent"
                                     << "index-1" << "internalIdents"
                                     << BSON("sorterIdent" << "internal-sorter-1"
                                                           << "sideWritesIdent"
                                                           << "internal-sideWrites-1"
                                                           << "skippedRecordsIdent"
                                                           << "internal-skippedRecords-1")))
                      << "indexBuildIdent" << "not/a/valid/ident");

        const auto entry = makeCommandOplogEntry(entryOpTime, nss, o, o2, uuid);
        unittest::ServerParameterGuard primaryDrivenIndexBuildsEnabled(
            "featureFlagPrimaryDrivenIndexBuilds", true);
        unittest::ServerParameterGuard resumablePrimaryDrivenIndexBuildsEnabled(
            "featureFlagResumablePrimaryDrivenIndexBuilds", true);
        auto result = IndexBuildOplogEntry::parse(_opCtx.get(), entry);
        ASSERT_EQ(result.getStatus(), ErrorCodes::BadValue);
        ASSERT_STRING_CONTAINS(result.getStatus().reason(), "is not valid");
    }

    // If 'indexBuildIdent' is present in o2 but the parsing node
    //  doesn't have the resumable-PDIB feature flag enabled, parsing still
    //  succeeds.
    {
        const auto singleIndexSpecs =
            BSON_ARRAY(BSON("v" << 2 << "key" << BSON("x" << 1) << "name" << "x_1"));
        const auto o = BSON("startIndexBuild" << ns << "indexBuildUUID" << indexBuildUUID
                                              << "indexes" << singleIndexSpecs);
        const auto wellFormedIdent = mongo::ident::generateNewIndexBuildIdent(indexBuildUUID);
        const auto o2 =
            BSON("indexes" << BSON_ARRAY(BSON("indexIdent"
                                              << "index-0" << "internalIdents"
                                              << BSON("sorterIdent"
                                                      << "internal-sorter-0" << "sideWritesIdent"
                                                      << "internal-sideWrites-0"
                                                      << "skippedRecordsIdent"
                                                      << "internal-skippedRecords-0")))
                           << "indexBuildIdent" << wellFormedIdent);

        const auto entry = makeCommandOplogEntry(entryOpTime, nss, o, o2, uuid);
        unittest::ServerParameterGuard primaryDrivenIndexBuildsEnabled(
            "featureFlagPrimaryDrivenIndexBuilds", true);
        // featureFlagResumablePrimaryDrivenIndexBuilds intentionally NOT enabled.
        auto parsed = unittest::assertGet(IndexBuildOplogEntry::parse(_opCtx.get(), entry));
        ASSERT_TRUE(parsed.indexBuildIdent);
        EXPECT_EQ(*parsed.indexBuildIdent, wellFormedIdent);
    }

    // Parsing fails when 'indexBuildIdent' is present but featureFlagPrimaryDrivenIndexBuilds
    // itself is disabled on the parsing node.
    {
        const auto singleIndexSpecs =
            BSON_ARRAY(BSON("v" << 2 << "key" << BSON("x" << 1) << "name" << "x_1"));
        const auto o = BSON("startIndexBuild" << ns << "indexBuildUUID" << indexBuildUUID
                                              << "indexes" << singleIndexSpecs);
        const auto wellFormedIdent = mongo::ident::generateNewIndexBuildIdent(indexBuildUUID);
        const auto o2 = BSON("indexes" << BSON_ARRAY(BSON("indexIdent" << "index-0"))
                                       << "indexBuildIdent" << wellFormedIdent);

        const auto entry = makeCommandOplogEntry(entryOpTime, nss, o, o2, uuid);
        // Neither PDIB nor resumable-PDIB enabled.
        auto result = IndexBuildOplogEntry::parse(_opCtx.get(), entry);
        ASSERT_EQ(result.getStatus(), ErrorCodes::BadValue);
        ASSERT_STRING_CONTAINS(result.getStatus().reason(),
                               "may only appear when primary-driven index builds are enabled");
    }

    {
        const auto o = BSON("startIndexBuild" << ns << "indexBuildUUID" << indexBuildUUID
                                              << "indexes" << indexSpecs);
        const auto entry = makeCommandOplogEntry(entryOpTime, nss, o, boost::none, uuid);
        auto parsed = unittest::assertGet(IndexBuildOplogEntry::parse(_opCtx.get(), entry));
        ASSERT_EQ(parsed.indexes.size(), 2);
        ASSERT(parsed.indexes[0].indexIdent.empty());
        ASSERT(parsed.indexes[1].indexIdent.empty());
    }

    {
        const auto o = BSON("commitIndexBuild" << ns << "indexBuildUUID" << indexBuildUUID
                                               << "indexes" << indexSpecs);
        const auto entry = makeCommandOplogEntry(entryOpTime, nss, o, boost::none, uuid);
        auto parsed = unittest::assertGet(IndexBuildOplogEntry::parse(_opCtx.get(), entry));
        ASSERT_EQ(parsed.collUUID, uuid);
        ASSERT_EQ(parsed.commandType, OplogEntry::CommandType::kCommitIndexBuild);
        ASSERT_EQ(parsed.commandName, "commitIndexBuild");
        ASSERT_EQ(toIndexNames(parsed.indexes), indexNames);
        ASSERT_BSONOBJ_VECTOR_EQ(toIndexSpecs(parsed.indexes), indexSpecs);
        ASSERT_EQ(parsed.indexes.size(), 2);
        ASSERT(parsed.indexes[0].indexIdent.empty());
        ASSERT(parsed.indexes[1].indexIdent.empty());
        ASSERT_FALSE(parsed.cause);
    }

    // commitIndexBuild with o2 containing indexIdents (no internalIdents).
    {
        const auto o = BSON("commitIndexBuild" << ns << "indexBuildUUID" << indexBuildUUID
                                               << "indexes" << indexSpecs);
        const auto o2 = BSON("indexes" << o2Indexes);
        const auto entry = makeCommandOplogEntry(entryOpTime, nss, o, o2, uuid);
        auto parsed = unittest::assertGet(IndexBuildOplogEntry::parse(_opCtx.get(), entry));
        ASSERT_EQ(parsed.commandType, OplogEntry::CommandType::kCommitIndexBuild);
        ASSERT_EQ(parsed.indexes.size(), 2);
        auto storageEngine = _opCtx->getServiceContext()->getStorageEngine();
        const auto& indexIdentUniqueTag0 =
            storageEngine->getIndexIdentUniqueTag(parsed.indexes[0].indexIdent, nss.dbName());
        const auto& indexIdentUniqueTag1 =
            storageEngine->getIndexIdentUniqueTag(parsed.indexes[1].indexIdent, nss.dbName());
        ASSERT_EQ(indexIdentUniqueTag0, o2Indexes[0].getField("indexIdent").str());
        ASSERT_EQ(indexIdentUniqueTag1, o2Indexes[1].getField("indexIdent").str());
        ASSERT_FALSE(parsed.indexes[0].sorterIdent);
        ASSERT_FALSE(parsed.indexes[0].sideWritesIdent);
        ASSERT_FALSE(parsed.indexes[0].constraintViolationsIdent);
        ASSERT_EQ(parsed.indexBuildMethod, IndexBuildMethodEnum::kHybrid);
    }

    // commitIndexBuild with o2 containing internalIdents (primaryDriven mode).
    {
        const auto o = BSON("commitIndexBuild" << ns << "indexBuildUUID" << indexBuildUUID
                                               << "indexes" << indexSpecs);
        const auto o2 =
            BSON("indexes" << BSON_ARRAY(
                     BSON("indexIdent" << "index-0" << "internalIdents"
                                       << BSON("sorterIdent" << "internal-sorter-0"
                                                             << "sideWritesIdent"
                                                             << "internal-sideWrites-0"
                                                             << "skippedRecordsIdent"
                                                             << "internal-skippedRecords-0"))
                     << BSON("indexIdent" << "index-1" << "internalIdents"
                                          << BSON("sorterIdent" << "internal-sorter-1"
                                                                << "sideWritesIdent"
                                                                << "internal-sideWrites-1"
                                                                << "skippedRecordsIdent"
                                                                << "internal-skippedRecords-1"))));
        const auto entry = makeCommandOplogEntry(entryOpTime, nss, o, o2, uuid);
        unittest::ServerParameterGuard primaryDrivenIndexBuildsEnabled(
            "featureFlagPrimaryDrivenIndexBuilds", true);
        auto parsed = unittest::assertGet(IndexBuildOplogEntry::parse(_opCtx.get(), entry));
        ASSERT_EQ(parsed.commandType, OplogEntry::CommandType::kCommitIndexBuild);
        ASSERT_EQ(parsed.indexBuildMethod, IndexBuildMethodEnum::kPrimaryDriven);
        ASSERT_EQ(parsed.indexes.size(), 2);
        ASSERT_TRUE(parsed.indexes[0].sorterIdent);
        ASSERT_TRUE(parsed.indexes[0].sideWritesIdent);
        ASSERT_TRUE(parsed.indexes[0].skippedRecordsIdent);
        ASSERT_FALSE(parsed.indexes[0].constraintViolationsIdent);
        EXPECT_EQ(*parsed.indexes[0].sorterIdent, "internal-sorter-0");
        EXPECT_EQ(*parsed.indexes[0].sideWritesIdent, "internal-sideWrites-0");
        EXPECT_EQ(*parsed.indexes[0].skippedRecordsIdent, "internal-skippedRecords-0");
        EXPECT_EQ(*parsed.indexes[1].sorterIdent, "internal-sorter-1");
    }

    // commitIndexBuild with o2 containing internalIdents is rejected when primaryDriven disabled.
    {
        const auto o = BSON("commitIndexBuild" << ns << "indexBuildUUID" << indexBuildUUID
                                               << "indexes" << indexSpecs);
        const auto o2 =
            BSON("indexes" << BSON_ARRAY(
                     BSON("indexIdent" << "index-0" << "internalIdents"
                                       << BSON("sorterIdent" << "internal-sorter-0"
                                                             << "sideWritesIdent"
                                                             << "internal-sideWrites-0"
                                                             << "skippedRecordsIdent"
                                                             << "internal-skippedRecords-0"))
                     << BSON("indexIdent" << "index-1" << "internalIdents"
                                          << BSON("sorterIdent" << "internal-sorter-1"
                                                                << "sideWritesIdent"
                                                                << "internal-sideWrites-1"
                                                                << "skippedRecordsIdent"
                                                                << "internal-skippedRecords-1"))));
        const auto entry = makeCommandOplogEntry(entryOpTime, nss, o, o2, uuid);
        // featureFlagPrimaryDrivenIndexBuilds intentionally NOT enabled
        auto result = IndexBuildOplogEntry::parse(_opCtx.get(), entry);
        ASSERT_EQ(result.getStatus(), ErrorCodes::BadValue);
    }

    {
        const auto o = BSON("commitIndexBuild" << ns << "indexBuildUUID" << indexBuildUUID
                                               << "indexes" << indexSpecs << "multikey"
                                               << BSON_ARRAY(BSONNULL << BSONNULL));
        const auto entry = makeCommandOplogEntry(entryOpTime, nss, o, boost::none, uuid);
        auto parsed = unittest::assertGet(IndexBuildOplogEntry::parse(_opCtx.get(), entry));
        ASSERT_EQ(parsed.collUUID, uuid);
        ASSERT_EQ(parsed.commandType, OplogEntry::CommandType::kCommitIndexBuild);
        ASSERT_EQ(parsed.commandName, "commitIndexBuild");
        ASSERT_EQ(toIndexNames(parsed.indexes), indexNames);
        ASSERT_BSONOBJ_VECTOR_EQ(toIndexSpecs(parsed.indexes), indexSpecs);
        ASSERT_EQ(parsed.indexes.size(), 2);
        ASSERT(parsed.indexes[0].indexIdent.empty());
        ASSERT(parsed.indexes[1].indexIdent.empty());
        ASSERT_FALSE(parsed.cause);
    }

    {
        BSONObjBuilder builder;
        builder.append("ok", false);
        const auto cause = Status(ErrorCodes::IndexBuildAborted, "aborted");
        cause.serializeErrorToBSON(&builder);
        const auto o =
            BSON("abortIndexBuild" << ns << "indexBuildUUID" << indexBuildUUID << "indexes"
                                   << indexSpecs << "cause" << builder.obj());
        const auto entry = makeCommandOplogEntry(entryOpTime, nss, o, boost::none, uuid);
        auto parsed = unittest::assertGet(IndexBuildOplogEntry::parse(_opCtx.get(), entry));
        ASSERT_EQ(parsed.collUUID, uuid);
        ASSERT_EQ(parsed.commandType, OplogEntry::CommandType::kAbortIndexBuild);
        ASSERT_EQ(parsed.commandName, "abortIndexBuild");
        ASSERT_EQ(toIndexNames(parsed.indexes), indexNames);
        ASSERT_BSONOBJ_VECTOR_EQ(toIndexSpecs(parsed.indexes), indexSpecs);
        ASSERT_EQ(parsed.indexes.size(), 2);
        ASSERT(parsed.indexes[0].indexIdent.empty());
        ASSERT(parsed.indexes[1].indexIdent.empty());
        ASSERT_EQ(parsed.cause, cause);
    }

    // abortIndexBuild with o2 containing indexIdents (no internalIdents).
    {
        BSONObjBuilder causeBuilder;
        causeBuilder.append("ok", false);
        const auto cause = Status(ErrorCodes::IndexBuildAborted, "aborted");
        cause.serializeErrorToBSON(&causeBuilder);
        const auto o =
            BSON("abortIndexBuild" << ns << "indexBuildUUID" << indexBuildUUID << "indexes"
                                   << indexSpecs << "cause" << causeBuilder.obj());
        const auto o2 = BSON("indexes" << o2Indexes);
        const auto entry = makeCommandOplogEntry(entryOpTime, nss, o, o2, uuid);
        auto parsed = unittest::assertGet(IndexBuildOplogEntry::parse(_opCtx.get(), entry));
        EXPECT_EQ(parsed.commandType, OplogEntry::CommandType::kAbortIndexBuild);
        ASSERT_EQ(parsed.indexes.size(), 2);
        auto storageEngine = _opCtx->getServiceContext()->getStorageEngine();
        const auto& indexIdentUniqueTag0 =
            storageEngine->getIndexIdentUniqueTag(parsed.indexes[0].indexIdent, nss.dbName());
        const auto& indexIdentUniqueTag1 =
            storageEngine->getIndexIdentUniqueTag(parsed.indexes[1].indexIdent, nss.dbName());
        EXPECT_EQ(indexIdentUniqueTag0, o2Indexes[0].getField("indexIdent").str());
        EXPECT_EQ(indexIdentUniqueTag1, o2Indexes[1].getField("indexIdent").str());
        EXPECT_FALSE(parsed.indexes[0].sorterIdent);
        EXPECT_FALSE(parsed.indexes[0].sideWritesIdent);
        EXPECT_FALSE(parsed.indexes[0].constraintViolationsIdent);
        EXPECT_EQ(parsed.indexBuildMethod, IndexBuildMethodEnum::kHybrid);
    }

    // abortIndexBuild with o2 containing internalIdents (primaryDriven mode).
    {
        BSONObjBuilder causeBuilder;
        causeBuilder.append("ok", false);
        const auto cause = Status(ErrorCodes::IndexBuildAborted, "aborted");
        cause.serializeErrorToBSON(&causeBuilder);
        const auto o =
            BSON("abortIndexBuild" << ns << "indexBuildUUID" << indexBuildUUID << "indexes"
                                   << indexSpecs << "cause" << causeBuilder.obj());
        const auto o2 =
            BSON("indexes" << BSON_ARRAY(
                     BSON("indexIdent" << "index-0" << "internalIdents"
                                       << BSON("sorterIdent" << "internal-sorter-0"
                                                             << "sideWritesIdent"
                                                             << "internal-sideWrites-0"
                                                             << "skippedRecordsIdent"
                                                             << "internal-skippedRecordsTracker-0"))
                     << BSON("indexIdent"
                             << "index-1" << "internalIdents"
                             << BSON("sorterIdent" << "internal-sorter-1"
                                                   << "sideWritesIdent"
                                                   << "internal-sideWrites-1"
                                                   << "skippedRecordsIdent"
                                                   << "internal-skippedRecordsTracker-1"))));
        const auto entry = makeCommandOplogEntry(entryOpTime, nss, o, o2, uuid);
        unittest::ServerParameterGuard primaryDrivenIndexBuildsEnabled(
            "featureFlagPrimaryDrivenIndexBuilds", true);
        auto parsed = unittest::assertGet(IndexBuildOplogEntry::parse(_opCtx.get(), entry));
        EXPECT_EQ(parsed.commandType, OplogEntry::CommandType::kAbortIndexBuild);
        EXPECT_EQ(parsed.indexBuildMethod, IndexBuildMethodEnum::kPrimaryDriven);
        ASSERT_EQ(parsed.indexes.size(), 2);
        ASSERT_TRUE(parsed.indexes[0].sorterIdent);
        ASSERT_TRUE(parsed.indexes[0].sideWritesIdent);
        ASSERT_TRUE(parsed.indexes[0].skippedRecordsIdent);
        EXPECT_FALSE(parsed.indexes[0].constraintViolationsIdent);
        EXPECT_EQ(*parsed.indexes[0].sorterIdent, "internal-sorter-0");
        EXPECT_EQ(*parsed.indexes[0].sideWritesIdent, "internal-sideWrites-0");
        EXPECT_EQ(*parsed.indexes[0].skippedRecordsIdent, "internal-skippedRecordsTracker-0");
        EXPECT_EQ(*parsed.indexes[1].sorterIdent, "internal-sorter-1");
    }

    // abortIndexBuild with o2 containing internalIdents is rejected when primaryDriven disabled.
    {
        BSONObjBuilder causeBuilder;
        causeBuilder.append("ok", false);
        const auto cause = Status(ErrorCodes::IndexBuildAborted, "aborted");
        cause.serializeErrorToBSON(&causeBuilder);
        const auto o =
            BSON("abortIndexBuild" << ns << "indexBuildUUID" << indexBuildUUID << "indexes"
                                   << indexSpecs << "cause" << causeBuilder.obj());
        const auto o2 =
            BSON("indexes" << BSON_ARRAY(
                     BSON("indexIdent" << "index-0" << "internalIdents"
                                       << BSON("sorterIdent" << "internal-sorter-0"
                                                             << "sideWritesIdent"
                                                             << "internal-sideWrites-0"
                                                             << "skippedRecordsIdent"
                                                             << "internal-skippedRecordsTracker-0"))
                     << BSON("indexIdent"
                             << "index-1" << "internalIdents"
                             << BSON("sorterIdent" << "internal-sorter-1"
                                                   << "sideWritesIdent"
                                                   << "internal-sideWrites-1"
                                                   << "skippedRecordsIdent"
                                                   << "internal-skippedRecordsTracker-1"))));
        const auto entry = makeCommandOplogEntry(entryOpTime, nss, o, o2, uuid);
        // featureFlagPrimaryDrivenIndexBuilds intentionally NOT enabled
        auto result = IndexBuildOplogEntry::parse(_opCtx.get(), entry);
        EXPECT_EQ(result.getStatus(), ErrorCodes::BadValue);
    }
}

void assertIndexBuildSkipsO2WhenParseO2False(OperationContext* opCtx,
                                             const OpTime& opTime,
                                             std::string_view commandName,
                                             OplogEntry::CommandType expectedCommandType) {
    const std::string ns = "test.coll";
    const auto nss = NamespaceString::createNamespaceString_forTest(ns);
    const UUID indexBuildUUID = UUID::gen();
    const std::vector<BSONObj> indexSpecs = {
        BSON("v" << 2 << "key" << BSON("x" << 1) << "name"
                 << "x_1"),
        BSON("v" << 2 << "key" << BSON("y" << 1) << "name"
                 << "y_1"),
    };
    const auto uuid = UUID::gen();

    BSONObjBuilder oBuilder;
    oBuilder << commandName << ns << "indexBuildUUID" << indexBuildUUID << "indexes" << indexSpecs;
    if (commandName == "abortIndexBuild") {
        BSONObjBuilder causeBuilder;
        causeBuilder.append("ok", false);
        Status(ErrorCodes::IndexBuildAborted, "aborted").serializeErrorToBSON(&causeBuilder);
        oBuilder << "cause" << causeBuilder.obj();
    }
    const auto o = oBuilder.obj();
    const auto o2 = BSON("indexes" << BSON_ARRAY(BSON("indexIdent" << "index-0")
                                                 << BSON("indexIdent" << "index-1")));
    const auto entry = makeCommandOplogEntry(opTime, nss, o, o2, uuid);

    auto parsed = unittest::assertGet(IndexBuildOplogEntry::parse(opCtx, entry, /*parseO2=*/false));
    ASSERT_EQ(parsed.commandType, expectedCommandType);
    ASSERT_EQ(parsed.indexes.size(), 2);
    // o2 was skipped, so idents should be empty.
    ASSERT(parsed.indexes[0].indexIdent.empty());
    ASSERT(parsed.indexes[1].indexIdent.empty());
}

TEST_F(OplogEntryTest, ParseStartIndexBuildSkipsO2WhenParseO2False) {
    assertIndexBuildSkipsO2WhenParseO2False(
        _opCtx.get(), entryOpTime, "startIndexBuild", OplogEntry::CommandType::kStartIndexBuild);
}

TEST_F(OplogEntryTest, ParseCommitIndexBuildSkipsO2WhenParseO2False) {
    assertIndexBuildSkipsO2WhenParseO2False(
        _opCtx.get(), entryOpTime, "commitIndexBuild", OplogEntry::CommandType::kCommitIndexBuild);
}

TEST_F(OplogEntryTest, ParseAbortIndexBuildSkipsO2WhenParseO2False) {
    assertIndexBuildSkipsO2WhenParseO2False(
        _opCtx.get(), entryOpTime, "abortIndexBuild", OplogEntry::CommandType::kAbortIndexBuild);
}

TEST_F(OplogEntryTest, ParseInvalidIndexBuildOplogEntry) {
    auto parse = [&](BSONObj o, boost::optional<BSONObj> o2 = boost::none) {
        auto entry = makeCommandOplogEntry(entryOpTime, nss, o, o2, UUID::gen());
        auto parsed = IndexBuildOplogEntry::parse(_opCtx.get(), entry);
        ASSERT_NOT_OK(parsed);
        return parsed.getStatus();
    };

    BSONObj baseObj =
        BSON("startIndexBuild" << "test.coll"
                               << "indexBuildUUID" << UUID::gen() << "indexes"
                               << BSON_ARRAY(BSON("v" << 2 << "key" << BSON("x" << 1) << "name"
                                                      << "x_1")));
    auto setField = [&](std::string_view name, auto value) {
        return baseObj.addFields(BSON(name << value));
    };

    ASSERT_EQ(parse(baseObj.removeField("indexBuildUUID")), ErrorCodes::BadValue);
    ASSERT_EQ(parse(baseObj.removeField("indexes")), ErrorCodes::BadValue);

    ASSERT_EQ(parse(setField("startIndexBuild", 1)), ErrorCodes::InvalidNamespace);
    ASSERT_EQ(parse(setField("indexBuildUUID", "")), ErrorCodes::InvalidUUID);
    ASSERT_EQ(parse(setField("indexes", "")), ErrorCodes::BadValue);
    ASSERT_EQ(parse(setField("indexes", BSON_ARRAY(""))), ErrorCodes::BadValue);
    ASSERT_EQ(parse(setField("indexes", BSON_ARRAY(BSON("nameless" << "")))),
              ErrorCodes::NoSuchKey);
    ASSERT_EQ(parse(setField("multikey", BSON_ARRAY(BSONNULL))), ErrorCodes::BadValue);
    // parse does not verify that the specs are valid beyond having names, so no further tests for
    // them here

    ASSERT_THROWS_CODE(parse(baseObj, BSONObj()), AssertionException, ErrorCodes::IDLFailedToParse);
    ASSERT_THROWS_CODE(
        parse(baseObj, BSON("indexes" << 1)), AssertionException, ErrorCodes::TypeMismatch);
    ASSERT_THROWS_CODE(parse(baseObj, BSON("indexes" << BSON_ARRAY(1))),
                       AssertionException,
                       ErrorCodes::TypeMismatch);
    ASSERT_THROWS_CODE(parse(baseObj, BSON("indexes" << BSON_ARRAY("malformed-ident"))),
                       AssertionException,
                       ErrorCodes::TypeMismatch);
    ASSERT_THROWS_CODE(
        parse(baseObj, BSON("indexes" << BSON_ARRAY(BSON("invalid-ident" << "ident")))),
        AssertionException,
        ErrorCodes::IDLFailedToParse);
    ASSERT_THROWS_CODE(parse(baseObj, BSON("indexes" << BSON_ARRAY(BSON("indexIdent" << 1)))),
                       AssertionException,
                       ErrorCodes::TypeMismatch);

    // Reject internalIdents when featureFlagPrimaryDrivenIndexBuilds is disabled.
    ASSERT_EQ(
        parse(baseObj,
              BSON("indexes" << BSON_ARRAY(BSON(
                       "indexIdent" << "index-0" << "internalIdents"
                                    << BSON("sorterIdent" << "internal-sorter-a"
                                                          << "sideWritesIdent"
                                                          << "internal-sideWrites-a"
                                                          << "skippedRecordsIdent"
                                                          << "internal-skippedRecords-a"
                                                          << "constraintViolationsIdent"
                                                          << "internal-constraintViolations-a"))))),
        ErrorCodes::BadValue);

    // Non-unique indexes always omit constraintViolationsIdent.
    {
        unittest::ServerParameterGuard primaryDrivenIndexBuildsEnabled(
            "featureFlagPrimaryDrivenIndexBuilds", true);
        auto parsed = unittest::assertGet(IndexBuildOplogEntry::parse(
            _opCtx.get(),
            makeCommandOplogEntry(
                entryOpTime,
                nss,
                baseObj,
                BSON("indexes" << BSON_ARRAY(
                         BSON("indexIdent" << "index-0" << "internalIdents"
                                           << BSON("sorterIdent" << "internal-sorter-a"
                                                                 << "sideWritesIdent"
                                                                 << "internal-sideWrites-a"
                                                                 << "skippedRecordsIdent"
                                                                 << "internal-skippedRecords-a")))),
                UUID::gen())));
        EXPECT_FALSE(parsed.indexes[0].constraintViolationsIdent);
    }

    // Reject an internalIdents object that omits one of its required non-optional fields.
    {
        unittest::ServerParameterGuard primaryDrivenIndexBuildsEnabled(
            "featureFlagPrimaryDrivenIndexBuilds", true);
        ASSERT_THROWS_CODE(
            parse(baseObj,
                  BSON("indexes" << BSON_ARRAY(BSON(
                           "indexIdent" << "index-0" << "internalIdents"
                                        << BSON("sorterIdent" << "internal-sorter-a"
                                                              << "skippedRecordsIdent"
                                                              << "internal-skippedRecords-a"))))),
            AssertionException,
            ErrorCodes::IDLFailedToParse);
    }

    // Reject a startIndexBuild batch where only some indexes specify internalIdents.
    {
        unittest::ServerParameterGuard primaryDrivenIndexBuildsEnabled(
            "featureFlagPrimaryDrivenIndexBuilds", true);
        const auto mixedBaseObj = BSON(
            "startIndexBuild" << "test.coll" << "indexBuildUUID" << UUID::gen() << "indexes"
                              << BSON_ARRAY(BSON("v" << 2 << "key" << BSON("x" << 1) << "name"
                                                     << "x_1")
                                            << BSON("v" << 2 << "key" << BSON("y" << 1) << "name"
                                                        << "y_1")));
        ASSERT_EQ(parse(mixedBaseObj,
                        BSON("indexes" << BSON_ARRAY(
                                 BSON("indexIdent"
                                      << "index-0" << "internalIdents"
                                      << BSON("sorterIdent" << "internal-sorter-0"
                                                            << "sideWritesIdent"
                                                            << "internal-sideWrites-0"
                                                            << "skippedRecordsIdent"
                                                            << "internal-skippedRecords-0"
                                                            << "constraintViolationsIdent"
                                                            << "internal-constraintViolations-0"))
                                 << BSON("indexIdent" << "index-1")))),
                  ErrorCodes::BadValue);
    }

    // Unique indexes require constraintViolationsIdent in primary-driven index builds.
    {
        unittest::ServerParameterGuard primaryDrivenIndexBuildsEnabled(
            "featureFlagPrimaryDrivenIndexBuilds", true);
        const auto uniqueBaseObj =
            BSON("startIndexBuild" << "test.coll" << "indexBuildUUID" << UUID::gen() << "indexes"
                                   << BSON_ARRAY(BSON("v" << 2 << "key" << BSON("x" << 1) << "name"
                                                          << "x_1"
                                                          << "unique" << true)));
        ASSERT_EQ(
            parse(uniqueBaseObj,
                  BSON("indexes" << BSON_ARRAY(BSON(
                           "indexIdent" << "index-0" << "internalIdents"
                                        << BSON("sorterIdent" << "internal-sorter-a"
                                                              << "sideWritesIdent"
                                                              << "internal-sideWrites-a"
                                                              << "skippedRecordsIdent"
                                                              << "internal-skippedRecords-a"))))),
            ErrorCodes::BadValue);
    }

    // _id indexes require constraintViolationsIdent in primary-driven index builds.
    {
        unittest::ServerParameterGuard primaryDrivenIndexBuildsEnabled(
            "featureFlagPrimaryDrivenIndexBuilds", true);
        const auto idBaseObj = BSON(
            "startIndexBuild" << "test.coll" << "indexBuildUUID" << UUID::gen() << "indexes"
                              << BSON_ARRAY(BSON("v" << 2 << "key" << BSON("_id" << 1) << "name"
                                                     << "_id_")));
        ASSERT_EQ(
            parse(idBaseObj,
                  BSON("indexes" << BSON_ARRAY(BSON(
                           "indexIdent" << "index-0" << "internalIdents"
                                        << BSON("sorterIdent" << "internal-sorter-a"
                                                              << "sideWritesIdent"
                                                              << "internal-sideWrites-a"
                                                              << "skippedRecordsIdent"
                                                              << "internal-skippedRecords-a"))))),
            ErrorCodes::BadValue);
    }

    baseObj =
        BSON("commitIndexBuild" << "test.coll" << "indexBuildUUID" << UUID::gen() << "indexes"
                                << BSON_ARRAY(BSON("v" << 2 << "key" << BSON("x" << 1) << "name"
                                                       << "x_1")
                                              << BSON("v" << 2 << "key" << BSON("y" << 1) << "name"
                                                          << "y_1")));

    ASSERT_EQ(parse(setField("multikey", 1)), ErrorCodes::BadValue);
    ASSERT_EQ(parse(setField("multikey", BSONObj{})), ErrorCodes::BadValue);
    ASSERT_EQ(parse(setField("multikey", BSON_ARRAY(BSONNULL))), ErrorCodes::BadValue);
    ASSERT_EQ(parse(setField("multikey", BSON_ARRAY(BSONNULL << 1))), ErrorCodes::BadValue);
    ASSERT_EQ(parse(setField("multikey", BSON_ARRAY(BSONNULL << BSONNULL << BSONNULL))),
              ErrorCodes::BadValue);

    // Invalid o2 for commitIndexBuild: malformed BSON.
    ASSERT_THROWS_CODE(parse(baseObj, BSONObj()), AssertionException, ErrorCodes::IDLFailedToParse);
    // Invalid o2 for commitIndexBuild: indexes field is not an array.
    ASSERT_THROWS_CODE(
        parse(baseObj, BSON("indexes" << 1)), AssertionException, ErrorCodes::TypeMismatch);
    // Invalid o2 for commitIndexBuild: element in indexes array is not an object.
    ASSERT_THROWS_CODE(parse(baseObj, BSON("indexes" << BSON_ARRAY(1))),
                       AssertionException,
                       ErrorCodes::TypeMismatch);
    // Invalid o2 for commitIndexBuild: missing indexIdent field.
    ASSERT_THROWS_CODE(
        parse(baseObj, BSON("indexes" << BSON_ARRAY(BSON("invalid-ident" << "ident")))),
        AssertionException,
        ErrorCodes::IDLFailedToParse);
    // Invalid o2 for commitIndexBuild: o.indexes count != o2.indexes count.
    ASSERT_EQ(parse(baseObj, BSON("indexes" << BSON_ARRAY(BSON("indexIdent" << "index-0")))),
              ErrorCodes::BadValue);
    // Reject internalIdents on commitIndexBuild when featureFlagPrimaryDrivenIndexBuilds disabled.
    ASSERT_EQ(
        parse(baseObj,
              BSON("indexes" << BSON_ARRAY(
                       BSON("indexIdent" << "index-0" << "internalIdents"
                                         << BSON("sorterIdent" << "s0" << "sideWritesIdent" << "sw0"
                                                               << "skippedRecordsIdent"
                                                               << "srt0"))
                       << BSON("indexIdent" << "index-1" << "internalIdents"
                                            << BSON("sorterIdent" << "s1" << "sideWritesIdent"
                                                                  << "sw1"
                                                                  << "skippedRecordsIdent"
                                                                  << "srt1"))))),
        ErrorCodes::BadValue);
    // Reject a commitIndexBuild batch where only some indexes specify internalIdents.
    {
        unittest::ServerParameterGuard primaryDrivenIndexBuildsEnabled(
            "featureFlagPrimaryDrivenIndexBuilds", true);
        ASSERT_EQ(
            parse(baseObj,
                  BSON("indexes" << BSON_ARRAY(
                           BSON("indexIdent" << "index-0" << "internalIdents"
                                             << BSON("sorterIdent" << "s0" << "sideWritesIdent"
                                                                   << "sw0"
                                                                   << "skippedRecordsIdent"
                                                                   << "srt0"))
                           << BSON("indexIdent" << "index-1")))),
            ErrorCodes::BadValue);
    }

    // Reject commitIndexBuild internalIdents missing required sideWritesIdent.
    {
        unittest::ServerParameterGuard primaryDrivenIndexBuildsEnabled(
            "featureFlagPrimaryDrivenIndexBuilds", true);
        ASSERT_THROWS_CODE(
            parse(
                baseObj,
                BSON("indexes" << BSON_ARRAY(
                         BSON("indexIdent" << "index-0" << "internalIdents"
                                           << BSON("sorterIdent" << "s0" << "skippedRecordsIdent"
                                                                 << "srt0"))
                         << BSON("indexIdent" << "index-1" << "internalIdents"
                                              << BSON("sorterIdent" << "s1" << "skippedRecordsIdent"
                                                                    << "srt1"))))),
            AssertionException,
            ErrorCodes::IDLFailedToParse);
    }

    // Reject commitIndexBuild internalIdents missing required sorterIdent.
    {
        unittest::ServerParameterGuard primaryDrivenIndexBuildsEnabled(
            "featureFlagPrimaryDrivenIndexBuilds", true);
        ASSERT_THROWS_CODE(
            parse(baseObj,
                  BSON("indexes" << BSON_ARRAY(
                           BSON("indexIdent"
                                << "index-0" << "internalIdents"
                                << BSON("sideWritesIdent" << "sw0" << "skippedRecordsIdent"
                                                          << "srt0"))
                           << BSON("indexIdent" << "index-1" << "internalIdents"
                                                << BSON("sideWritesIdent" << "sw1"
                                                                          << "skippedRecordsIdent"
                                                                          << "srt1"))))),
            AssertionException,
            ErrorCodes::IDLFailedToParse);
    }

    // Reject commitIndexBuild internalIdents missing required skippedRecordsIdent.
    {
        unittest::ServerParameterGuard primaryDrivenIndexBuildsEnabled(
            "featureFlagPrimaryDrivenIndexBuilds", true);
        ASSERT_THROWS_CODE(
            parse(baseObj,
                  BSON("indexes" << BSON_ARRAY(
                           BSON("indexIdent" << "index-0" << "internalIdents"
                                             << BSON("sorterIdent" << "s0" << "sideWritesIdent"
                                                                   << "sw0"))
                           << BSON("indexIdent" << "index-1" << "internalIdents"
                                                << BSON("sorterIdent" << "s1" << "sideWritesIdent"
                                                                      << "sw1"))))),
            AssertionException,
            ErrorCodes::IDLFailedToParse);
    }

    // Invalid o2 for commitIndexBuild: malformed BSON.
    ASSERT_THROWS_CODE(parse(baseObj, BSONObj()), AssertionException, ErrorCodes::IDLFailedToParse);
    // Invalid o2 for commitIndexBuild: indexes field is not an array.
    ASSERT_THROWS_CODE(
        parse(baseObj, BSON("indexes" << 1)), AssertionException, ErrorCodes::TypeMismatch);
    // Invalid o2 for commitIndexBuild: element in indexes array is not an object.
    ASSERT_THROWS_CODE(parse(baseObj, BSON("indexes" << BSON_ARRAY(1))),
                       AssertionException,
                       ErrorCodes::TypeMismatch);
    // Invalid o2 for commitIndexBuild: missing indexIdent field.
    ASSERT_THROWS_CODE(
        parse(baseObj, BSON("indexes" << BSON_ARRAY(BSON("invalid-ident" << "ident")))),
        AssertionException,
        ErrorCodes::IDLFailedToParse);
    // Invalid o2 for commitIndexBuild: o.indexes count != o2.indexes count.
    ASSERT_EQ(parse(baseObj, BSON("indexes" << BSON_ARRAY(BSON("indexIdent" << "index-0")))),
              ErrorCodes::BadValue);
    // Reject internalIdents on commitIndexBuild when featureFlagPrimaryDrivenIndexBuilds disabled.
    ASSERT_EQ(
        parse(baseObj,
              BSON("indexes" << BSON_ARRAY(
                       BSON("indexIdent" << "index-0" << "internalIdents"
                                         << BSON("sorterIdent" << "s0" << "sideWritesIdent" << "sw0"
                                                               << "skippedRecordsIdent"
                                                               << "srt0"))
                       << BSON("indexIdent" << "index-1" << "internalIdents"
                                            << BSON("sorterIdent" << "s1" << "sideWritesIdent"
                                                                  << "sw1"
                                                                  << "skippedRecordsIdent"
                                                                  << "srt1"))))),
        ErrorCodes::BadValue);
    // Reject a commitIndexBuild batch where only some indexes specify internalIdents.
    {
        unittest::ServerParameterGuard primaryDrivenIndexBuildsEnabled(
            "featureFlagPrimaryDrivenIndexBuilds", true);
        ASSERT_EQ(
            parse(baseObj,
                  BSON("indexes" << BSON_ARRAY(
                           BSON("indexIdent" << "index-0" << "internalIdents"
                                             << BSON("sorterIdent" << "s0" << "sideWritesIdent"
                                                                   << "sw0"
                                                                   << "skippedRecordsIdent"
                                                                   << "srt0"))
                           << BSON("indexIdent" << "index-1")))),
            ErrorCodes::BadValue);
    }

    // Reject commitIndexBuild internalIdents missing required sideWritesIdent.
    {
        unittest::ServerParameterGuard primaryDrivenIndexBuildsEnabled(
            "featureFlagPrimaryDrivenIndexBuilds", true);
        ASSERT_THROWS_CODE(
            parse(
                baseObj,
                BSON("indexes" << BSON_ARRAY(
                         BSON("indexIdent" << "index-0" << "internalIdents"
                                           << BSON("sorterIdent" << "s0" << "skippedRecordsIdent"
                                                                 << "srt0"))
                         << BSON("indexIdent" << "index-1" << "internalIdents"
                                              << BSON("sorterIdent" << "s1" << "skippedRecordsIdent"
                                                                    << "srt1"))))),
            AssertionException,
            ErrorCodes::IDLFailedToParse);
    }

    // Reject commitIndexBuild internalIdents missing required sorterIdent.
    {
        unittest::ServerParameterGuard primaryDrivenIndexBuildsEnabled(
            "featureFlagPrimaryDrivenIndexBuilds", true);
        ASSERT_THROWS_CODE(
            parse(baseObj,
                  BSON("indexes" << BSON_ARRAY(
                           BSON("indexIdent"
                                << "index-0" << "internalIdents"
                                << BSON("sideWritesIdent" << "sw0" << "skippedRecordsIdent"
                                                          << "srt0"))
                           << BSON("indexIdent" << "index-1" << "internalIdents"
                                                << BSON("sideWritesIdent" << "sw1"
                                                                          << "skippedRecordsIdent"
                                                                          << "srt1"))))),
            AssertionException,
            ErrorCodes::IDLFailedToParse);
    }

    // Reject commitIndexBuild internalIdents missing required skippedRecordsIdent.
    {
        unittest::ServerParameterGuard primaryDrivenIndexBuildsEnabled(
            "featureFlagPrimaryDrivenIndexBuilds", true);
        ASSERT_THROWS_CODE(
            parse(baseObj,
                  BSON("indexes" << BSON_ARRAY(
                           BSON("indexIdent" << "index-0" << "internalIdents"
                                             << BSON("sorterIdent" << "s0" << "sideWritesIdent"
                                                                   << "sw0"))
                           << BSON("indexIdent" << "index-1" << "internalIdents"
                                                << BSON("sorterIdent" << "s1" << "sideWritesIdent"
                                                                      << "sw1"))))),
            AssertionException,
            ErrorCodes::IDLFailedToParse);
    }

    // Unique indexes require constraintViolationsIdent in primary-driven index builds.
    {
        const auto uniqueIndexSpecs =
            BSON_ARRAY(BSON("v" << 2 << "key" << BSON("x" << 1) << "name"
                                << "x_1"
                                << "unique" << true)
                       << BSON("v" << 2 << "key" << BSON("y" << 1) << "name"
                                   << "y_1"
                                   << "unique" << true));
        const auto uniqueBaseObj = BSON("commitIndexBuild" << "test.coll"
                                                           << "indexBuildUUID" << UUID::gen()
                                                           << "indexes" << uniqueIndexSpecs);
        unittest::ServerParameterGuard primaryDrivenIndexBuildsEnabled(
            "featureFlagPrimaryDrivenIndexBuilds", true);
        ASSERT_EQ(
            parse(uniqueBaseObj,
                  BSON("indexes" << BSON_ARRAY(
                           BSON("indexIdent"
                                << "index-0" << "internalIdents"
                                << BSON("sorterIdent" << "internal-sorter-0" << "sideWritesIdent"
                                                      << "internal-sideWrites-0"
                                                      << "skippedRecordsIdent"
                                                      << "internal-skippedRecords-0"))
                           << BSON("indexIdent"
                                   << "index-1" << "internalIdents"
                                   << BSON("sorterIdent" << "internal-sorter-1" << "sideWritesIdent"
                                                         << "internal-sideWrites-1"
                                                         << "skippedRecordsIdent"
                                                         << "internal-skippedRecords-1"))))),
            ErrorCodes::BadValue);
    }

    baseObj =
        BSON("abortIndexBuild" << "test.coll"
                               << "indexBuildUUID" << UUID::gen() << "indexes"
                               << BSON_ARRAY(BSON("v" << 2 << "key" << BSON("x" << 1) << "name"
                                                      << "x_1")));
    ASSERT_EQ(parse(baseObj), ErrorCodes::BadValue);
    ASSERT_EQ(parse(setField("cause", 1)), ErrorCodes::BadValue);
    ASSERT_EQ(parse(setField("multikey", BSON_ARRAY(BSONNULL))), ErrorCodes::BadValue);

    // The cause field being an object which can't be interpreted as a Status results in the
    // top-level parse succeeding and the "cause" field reporting a parse error
    {
        auto entry = makeCommandOplogEntry(
            entryOpTime, nss, setField("cause", BSONObj()), boost::none, UUID::gen());
        auto parsed = IndexBuildOplogEntry::parse(_opCtx.get(), entry);
        ASSERT_OK(parsed);
        ASSERT_NOT_OK(parsed.getValue().cause);
    }

    // Switch to a 2-index abortIndexBuild with a valid cause for o2 validation tests.
    {
        BSONObjBuilder causeBuilder;
        causeBuilder.append("ok", false);
        Status(ErrorCodes::IndexBuildAborted, "aborted").serializeErrorToBSON(&causeBuilder);
        baseObj = BSON("abortIndexBuild"
                       << "test.coll"
                       << "indexBuildUUID" << UUID::gen() << "indexes"
                       << BSON_ARRAY(BSON("v" << 2 << "key" << BSON("x" << 1) << "name"
                                              << "x_1")
                                     << BSON("v" << 2 << "key" << BSON("y" << 1) << "name"
                                                 << "y_1"))
                       << "cause" << causeBuilder.obj());
    }

    // Invalid o2 for abortIndexBuild: malformed BSON.
    ASSERT_THROWS_CODE(parse(baseObj, BSONObj()), AssertionException, ErrorCodes::IDLFailedToParse);
    // Invalid o2 for abortIndexBuild: indexes field is not an array.
    ASSERT_THROWS_CODE(
        parse(baseObj, BSON("indexes" << 1)), AssertionException, ErrorCodes::TypeMismatch);
    // Invalid o2 for abortIndexBuild: element in indexes array is not an object.
    ASSERT_THROWS_CODE(parse(baseObj, BSON("indexes" << BSON_ARRAY(1))),
                       AssertionException,
                       ErrorCodes::TypeMismatch);
    // Invalid o2 for abortIndexBuild: missing indexIdent field.
    ASSERT_THROWS_CODE(
        parse(baseObj, BSON("indexes" << BSON_ARRAY(BSON("invalid-ident" << "ident")))),
        AssertionException,
        ErrorCodes::IDLFailedToParse);
    // Invalid o2 for abortIndexBuild: o.indexes count != o2.indexes count.
    ASSERT_EQ(parse(baseObj, BSON("indexes" << BSON_ARRAY(BSON("indexIdent" << "index-0")))),
              ErrorCodes::BadValue);
    // Reject internalIdents on abortIndexBuild when featureFlagPrimaryDrivenIndexBuilds disabled.
    ASSERT_EQ(
        parse(baseObj,
              BSON("indexes" << BSON_ARRAY(
                       BSON("indexIdent" << "index-0" << "internalIdents"
                                         << BSON("sorterIdent" << "s0" << "sideWritesIdent" << "sw0"
                                                               << "skippedRecordsIdent"
                                                               << "srt0"))
                       << BSON("indexIdent" << "index-1" << "internalIdents"
                                            << BSON("sorterIdent" << "s1" << "sideWritesIdent"
                                                                  << "sw1"
                                                                  << "skippedRecordsIdent"
                                                                  << "srt1"))))),
        ErrorCodes::BadValue);
    // Reject an abortIndexBuild batch where only some indexes specify internalIdents.
    {
        unittest::ServerParameterGuard primaryDrivenIndexBuildsEnabled(
            "featureFlagPrimaryDrivenIndexBuilds", true);
        ASSERT_EQ(
            parse(baseObj,
                  BSON("indexes" << BSON_ARRAY(
                           BSON("indexIdent" << "index-0" << "internalIdents"
                                             << BSON("sorterIdent" << "s0" << "sideWritesIdent"
                                                                   << "sw0"
                                                                   << "skippedRecordsIdent"
                                                                   << "srt0"))
                           << BSON("indexIdent" << "index-1")))),
            ErrorCodes::BadValue);
    }

    // Reject abortIndexBuild internalIdents missing required sideWritesIdent.
    {
        unittest::ServerParameterGuard primaryDrivenIndexBuildsEnabled(
            "featureFlagPrimaryDrivenIndexBuilds", true);
        ASSERT_THROWS_CODE(
            parse(
                baseObj,
                BSON("indexes" << BSON_ARRAY(
                         BSON("indexIdent" << "index-0" << "internalIdents"
                                           << BSON("sorterIdent" << "s0" << "skippedRecordsIdent"
                                                                 << "srt0"))
                         << BSON("indexIdent" << "index-1" << "internalIdents"
                                              << BSON("sorterIdent" << "s1" << "skippedRecordsIdent"
                                                                    << "srt1"))))),
            AssertionException,
            ErrorCodes::IDLFailedToParse);
    }

    // Reject abortIndexBuild internalIdents missing required sorterIdent.
    {
        unittest::ServerParameterGuard primaryDrivenIndexBuildsEnabled(
            "featureFlagPrimaryDrivenIndexBuilds", true);
        ASSERT_THROWS_CODE(
            parse(baseObj,
                  BSON("indexes" << BSON_ARRAY(
                           BSON("indexIdent"
                                << "index-0" << "internalIdents"
                                << BSON("sideWritesIdent" << "sw0" << "skippedRecordsIdent"
                                                          << "srt0"))
                           << BSON("indexIdent" << "index-1" << "internalIdents"
                                                << BSON("sideWritesIdent" << "sw1"
                                                                          << "skippedRecordsIdent"
                                                                          << "srt1"))))),
            AssertionException,
            ErrorCodes::IDLFailedToParse);
    }

    // Reject abortIndexBuild internalIdents missing required skippedRecordsIdent.
    {
        unittest::ServerParameterGuard primaryDrivenIndexBuildsEnabled(
            "featureFlagPrimaryDrivenIndexBuilds", true);
        ASSERT_THROWS_CODE(
            parse(baseObj,
                  BSON("indexes" << BSON_ARRAY(
                           BSON("indexIdent" << "index-0" << "internalIdents"
                                             << BSON("sorterIdent" << "s0" << "sideWritesIdent"
                                                                   << "sw0"))
                           << BSON("indexIdent" << "index-1" << "internalIdents"
                                                << BSON("sorterIdent" << "s1" << "sideWritesIdent"
                                                                      << "sw1"))))),
            AssertionException,
            ErrorCodes::IDLFailedToParse);
    }
}

// The caller is expected to only call parse on command entries with a command type of
// startIndexBuild, commitIndexBuild, or abortIndexBuild.
using OplogEntryTestDeathTest = OplogEntryTest;
DEATH_TEST_F(OplogEntryTestDeathTest, ParseNonCommandOperation, "kCommand") {
    // Deliberately create a NON-command op in the command namespace.
    auto entry = makeInsertDocumentOplogEntry(entryOpTime, nss.getCommandNS(), BSONObj{});
    IndexBuildOplogEntry::parse(_opCtx.get(), entry).getValue();
}

DEATH_TEST_F(OplogEntryTestDeathTest, ParseWrongCommandOperation, "CommandType") {
    // A valid command type, but not one supported by this function
    auto entry = makeCommandOplogEntry(
        entryOpTime, nss, BSON("applyOps" << "test.coll"), boost::none, UUID::gen());
    IndexBuildOplogEntry::parse(_opCtx.get(), entry).getValue();
}

TEST_F(OplogEntryTest, GetAndSetCommitTransactionTimestamp) {
    const BSONObj doc = BSON("_id" << docId << "a" << 5);
    auto entry = makeInsertDocumentOplogEntry(entryOpTime, nss, doc);

    // The commitTransactionTimestamp should start out uninitialized.
    ASSERT(!entry.getCommitTransactionTimestamp());

    // Set the commitTransactionTimestamp for the first time.
    auto commitTransactionTimestamp0 = Timestamp(100, 1);
    entry.setCommitTransactionTimestamp(commitTransactionTimestamp0);
    ASSERT_EQ(entry.getCommitTransactionTimestamp(), commitTransactionTimestamp0);

    // Set the commitTransactionTimestamp again.
    auto commitTransactionTimestamp1 = Timestamp(101, 1);
    entry.setCommitTransactionTimestamp(commitTransactionTimestamp1);
    ASSERT_EQ(entry.getCommitTransactionTimestamp(), commitTransactionTimestamp1);
}

TEST_F(OplogEntryTest, ToBSONForLoggingIncludesCommitTransactionTimestamp) {
    const BSONObj doc = BSON("_id" << docId << "a" << 5);
    auto entry = makeInsertDocumentOplogEntry(entryOpTime, nss, doc);

    auto commitTransactionTimestamp = Timestamp(100, 1);
    entry.setCommitTransactionTimestamp(commitTransactionTimestamp);
    ASSERT_EQ(entry.getCommitTransactionTimestamp(), commitTransactionTimestamp);

    auto obj = entry.toBSONForLogging();
    auto elt = obj[kExtractedCommitTransactionTimestampField];
    ASSERT(!elt.eoo());
    ASSERT_EQ(elt.timestamp(), commitTransactionTimestamp);
}

TEST_F(OplogEntryTest, ToBSONForDurableOplogEntryDoesNotIncludeCommitTransactionTimestamp) {
    const BSONObj doc = BSON("_id" << docId << "a" << 5);
    auto entry = makeInsertDocumentOplogEntry(entryOpTime, nss, doc);

    auto commitTransactionTimestamp = Timestamp(100, 1);
    entry.setCommitTransactionTimestamp(commitTransactionTimestamp);
    ASSERT_EQ(entry.getCommitTransactionTimestamp(), commitTransactionTimestamp);

    auto obj = entry.getEntry().toBSON();
    auto elt = obj[kExtractedCommitTransactionTimestampField];
    ASSERT(elt.eoo());
}

TEST_F(OplogEntryTest, ExtractCommitTransactionTimestampSucceeds_CommitTransactionOplogEntry) {
    OperationSessionInfo osi;
    osi.setSessionId(makeLogicalSessionIdForTest());
    osi.setTxnNumber(0);

    auto commitTimestamp = Timestamp(100, 0);
    auto opTime = repl::OpTime(Timestamp(101, 0), 0);
    auto entry = repl::makeCommitTransactionOplogEntry(opTime, osi, commitTimestamp, opTime);
    ASSERT_EQ(entry.extractCommitTransactionTimestamp(), commitTimestamp);
}

TEST_F(OplogEntryTest,
       ExtractCommitTransactionTimestampFails_CommitTransactionOplogEntryNoSessionId) {
    OperationSessionInfo osi;
    osi.setTxnNumber(0);

    auto commitTimestamp = Timestamp(100, 0);
    auto opTime = repl::OpTime(Timestamp(101, 0), 0);
    auto entry = repl::makeCommitTransactionOplogEntry(opTime, osi, commitTimestamp, opTime);

    auto swCommitTimestamp = entry.extractCommitTransactionTimestamp();
    ASSERT_EQ(swCommitTimestamp.getStatus().code(), 11730800);
}

TEST_F(OplogEntryTest, ExtractCommitTransactionTimestampFails_CommitTransactionOplogEntryNoTxnNum) {
    OperationSessionInfo osi;
    osi.setSessionId(makeLogicalSessionIdForTest());

    auto commitTimestamp = Timestamp(100, 0);
    auto opTime = repl::OpTime(Timestamp(101, 0), 0);
    auto entry = repl::makeCommitTransactionOplogEntry(opTime, osi, commitTimestamp, opTime);

    auto swCommitTimestamp = entry.extractCommitTransactionTimestamp();
    ASSERT_EQ(swCommitTimestamp.getStatus().code(), 11730800);
}

TEST_F(OplogEntryTest,
       ExtractCommitTransactionTimestampSucceeds_TerminalApplyOpsOplogEntryUnpreparedTxn) {
    OperationSessionInfo osi;
    osi.setSessionId(makeLogicalSessionIdForTest());
    osi.setTxnNumber(0);

    auto uuid = UUID::gen();
    auto op = repl::MutableOplogEntry::makeInsertOperation(
        nss, uuid, BSON("_id" << 0 << "x" << 10), BSON("_id" << 0));
    auto opTime = repl::OpTime(Timestamp(100, 0), 0);
    auto entry = repl::makeApplyOpsOplogEntry(opTime,
                                              {op},
                                              osi,
                                              Date_t::now(),
                                              /*stmtIds=*/{},
                                              /*prevWriteOpTimeInTransaction=*/repl::OpTime(),
                                              /*multiOpType=*/boost::none);
    ASSERT_EQ(entry.extractCommitTransactionTimestamp(), opTime.getTimestamp());
}

TEST_F(OplogEntryTest,
       ExtractCommitTransactionTimestampFails_TerminalApplyOpsOplogEntryNoSessionId) {
    OperationSessionInfo osi;
    osi.setTxnNumber(0);

    auto uuid = UUID::gen();
    auto op = repl::MutableOplogEntry::makeInsertOperation(
        nss, uuid, BSON("_id" << 0 << "x" << 10), BSON("_id" << 0));
    auto opTime = repl::OpTime(Timestamp(100, 0), 0);
    auto entry = repl::makeApplyOpsOplogEntry(opTime,
                                              {op},
                                              osi,
                                              Date_t::now(),
                                              /*stmtIds=*/{},
                                              /*prevWriteOpTimeInTransaction=*/repl::OpTime(),
                                              /*multiOpType=*/boost::none);

    auto swCommitTimestamp = entry.extractCommitTransactionTimestamp();
    ASSERT_EQ(swCommitTimestamp.getStatus().code(), 11730800);
}

TEST_F(OplogEntryTest, ExtractCommitTransactionTimestampFails_TerminalApplyOpsOplogEntryNoTxnNum) {
    OperationSessionInfo osi;
    osi.setSessionId(makeLogicalSessionIdForTest());

    auto uuid = UUID::gen();
    auto op = repl::MutableOplogEntry::makeInsertOperation(
        nss, uuid, BSON("_id" << 0 << "x" << 10), BSON("_id" << 0));
    auto opTime = repl::OpTime(Timestamp(100, 0), 0);
    auto entry = repl::makeApplyOpsOplogEntry(opTime,
                                              {op},
                                              osi,
                                              Date_t::now(),
                                              /*stmtIds=*/{},
                                              /*prevWriteOpTimeInTransaction=*/repl::OpTime(),
                                              /*multiOpType=*/boost::none);
    auto swCommitTimestamp = entry.extractCommitTransactionTimestamp();
    ASSERT_EQ(swCommitTimestamp.getStatus().code(), 11730800);
}

TEST_F(OplogEntryTest,
       ExtractCommitTransactionTimestampFails_TerminalApplyOpsOplogEntryRetryableWrite) {
    OperationSessionInfo osi;
    osi.setSessionId(makeLogicalSessionIdForTest());
    osi.setTxnNumber(0);

    auto uuid = UUID::gen();
    auto op = repl::MutableOplogEntry::makeInsertOperation(
        nss, uuid, BSON("_id" << 0 << "x" << 10), BSON("_id" << 0));
    auto opTime = repl::OpTime(Timestamp(100, 0), 0);
    auto entry = repl::makeApplyOpsOplogEntry(opTime,
                                              {op},
                                              osi,
                                              Date_t::now(),
                                              /*stmtIds=*/{},
                                              /*prevWriteOpTimeInTransaction=*/repl::OpTime(),
                                              MultiOplogEntryType::kApplyOpsAppliedSeparately);

    auto swCommitTimestamp = entry.extractCommitTransactionTimestamp();
    ASSERT_EQ(swCommitTimestamp.getStatus().code(), 11730800);
}

TEST_F(OplogEntryTest, ExtractCommitTransactionTimestampFails_PartialApplyOpsOplogEntry) {
    OperationSessionInfo osi;
    osi.setSessionId(makeLogicalSessionIdForTest());
    osi.setTxnNumber(0);

    auto uuid = UUID::gen();
    auto op = repl::MutableOplogEntry::makeInsertOperation(
        nss, uuid, BSON("_id" << 0 << "x" << 10), BSON("_id" << 0));
    auto opTime = repl::OpTime(Timestamp(100, 0), 0);
    auto entry = repl::makeApplyOpsOplogEntry(opTime,
                                              {op},
                                              osi,
                                              Date_t::now(),
                                              /*stmtIds=*/{},
                                              /*prevWriteOpTimeInTransaction=*/repl::OpTime(),
                                              /*multiOpType=*/boost::none,
                                              repl::ApplyOpsType::kPartial);

    auto swCommitTimestamp = entry.extractCommitTransactionTimestamp();
    ASSERT_EQ(swCommitTimestamp.getStatus().code(), 11730801);
}

TEST_F(OplogEntryTest, ExtractCommitTransactionTimestampFails_PrepareApplyOpsOplogEntry) {
    OperationSessionInfo osi;
    osi.setSessionId(makeLogicalSessionIdForTest());
    osi.setTxnNumber(0);

    auto uuid = UUID::gen();
    auto op = repl::MutableOplogEntry::makeInsertOperation(
        nss, uuid, BSON("_id" << 0 << "x" << 10), BSON("_id" << 0));
    auto opTime = repl::OpTime(Timestamp(100, 0), 0);
    auto entry = repl::makeApplyOpsOplogEntry(opTime,
                                              {op},
                                              osi,
                                              Date_t::now(),
                                              /*stmtIds=*/{},
                                              /*prevWriteOpTimeInTransaction=*/repl::OpTime(),
                                              /*multiOpType=*/boost::none,
                                              repl::ApplyOpsType::kPrepare);

    auto swCommitTimestamp = entry.extractCommitTransactionTimestamp();
    ASSERT_EQ(swCommitTimestamp.getStatus().code(), 11730801);
}

TEST_F(OplogEntryTest, ExtractCommitTransactionTimestampFails_AbortTransactionOplogEntry) {
    OperationSessionInfo osi;
    osi.setSessionId(makeLogicalSessionIdForTest());
    osi.setTxnNumber(0);

    auto commitTimestamp = Timestamp(100, 0);
    auto opTime = repl::OpTime(Timestamp(101, 0), 0);
    auto entry = repl::makeAbortTransactionOplogEntry(opTime, osi, opTime);

    auto swCommitTimestamp = entry.extractCommitTransactionTimestamp();
    ASSERT_EQ(swCommitTimestamp.getStatus().code(), 11730801);
}

TEST_F(OplogEntryTest, ExtractCommitTransactionTimestampFails_CRUDOplogEntry) {
    OperationSessionInfo osi;
    osi.setSessionId(makeLogicalSessionIdForTest());
    osi.setTxnNumber(0);

    auto opTime = repl::OpTime(Timestamp(100, 0), 0);
    BSONObj doc = BSON("_id" << 0 << "x" << 10);
    auto entry = makeInsertDocumentOplogEntryWithSessionInfo(opTime, nss, doc, osi);

    auto swCommitTimestamp = entry.extractCommitTransactionTimestamp();
    ASSERT_EQ(swCommitTimestamp.getStatus().code(), 11730800);
}

TEST_F(OplogEntryTest, ExtractCommitTransactionTimestampFails_NoopOplogEntry) {
    auto opTime = repl::OpTime(Timestamp(100, 0), 0);
    auto uuid = UUID::gen();
    auto sessionId = makeLogicalSessionIdForTest();
    auto txnNumber = 0;
    auto entry = makeNoopOplogEntry(
        opTime, nss, uuid, sessionId, txnNumber, /*stmtIds=*/{}, /*prevOpTime=*/repl::OpTime());

    auto swCommitTimestamp = entry.extractCommitTransactionTimestamp();
    ASSERT_EQ(swCommitTimestamp.getStatus().code(), 11730800);
}

TEST_F(OplogEntryTest, SizeMetadataSingleOpRoundTrip) {
    const int32_t opSizeBytes = 42;
    SingleOpSizeMetadata expectedSizeMetadata;
    expectedSizeMetadata.setSz(opSizeBytes);

    const BSONObj oplogEntryBson = [&] {
        BSONObjBuilder bob;
        bob.append("ts", Timestamp(1, 1));
        bob.append("t", 1LL);
        bob.append("op", "i");
        bob.append("ns", nss.ns_forTest());
        bob.append("wall", Date_t());
        bob.append("o", BSON("_id" << 1));
        bob.append("m", expectedSizeMetadata.toBSON());
        return bob.obj();
    }();

    const auto entry = unittest::assertGet(DurableOplogEntry::parse(oplogEntryBson));
    const auto& parsedSizeMetadata = entry.getSizeMetadata();
    ASSERT_TRUE(parsedSizeMetadata.has_value());
    const auto* parsedSingleOpSizeMetadata =
        std::get_if<SingleOpSizeMetadata>(&parsedSizeMetadata.value());
    ASSERT_NE(parsedSingleOpSizeMetadata, nullptr);
    EXPECT_EQ(expectedSizeMetadata.getSz(), parsedSingleOpSizeMetadata->getSz());
}

TEST_F(OplogEntryTest, SizeMetadataSingleOpAbsentSzRoundTrip) {
    SingleOpSizeMetadata expectedSizeMetadata;
    ASSERT_FALSE(expectedSizeMetadata.getSz().has_value());

    const BSONObj oplogEntryBson = [&] {
        BSONObjBuilder bob;
        bob.append("ts", Timestamp(1, 1));
        bob.append("t", 1LL);
        bob.append("op", "i");
        bob.append("ns", nss.ns_forTest());
        bob.append("wall", Date_t());
        bob.append("o", BSON("_id" << 1));
        bob.append("m", expectedSizeMetadata.toBSON());
        return bob.obj();
    }();

    const auto entry = unittest::assertGet(DurableOplogEntry::parse(oplogEntryBson));
    const auto& parsedSizeMetadata = entry.getSizeMetadata();
    ASSERT_TRUE(parsedSizeMetadata.has_value());
    const auto* parsedSingleOpSizeMetadata =
        std::get_if<SingleOpSizeMetadata>(&parsedSizeMetadata.value());
    ASSERT_NE(parsedSingleOpSizeMetadata, nullptr);
    EXPECT_FALSE(parsedSingleOpSizeMetadata->getSz().has_value());
}

TEST_F(OplogEntryTest, SizeMetadataMultiOpRoundTrip) {
    const CollectionHash expectedHash{0x0011223344556677ULL};

    MultiOpSizeMetadata expectedMeta1;
    expectedMeta1.setUuid(UUID::gen());
    expectedMeta1.setSz(100);
    expectedMeta1.setCt(3);
    expectedMeta1.setH(expectedHash);

    // 'h' is optional; leave it unset on the second entry.
    MultiOpSizeMetadata expectedMeta2;
    expectedMeta2.setUuid(UUID::gen());
    expectedMeta2.setSz(200);
    expectedMeta2.setCt(5);

    const BSONObj oplogEntryBson = [&] {
        BSONObjBuilder bob;
        bob.append("ts", Timestamp(1, 1));
        bob.append("t", 1LL);
        bob.append("op", "c");
        bob.append("ns", nss.ns_forTest());
        bob.append("wall", Date_t());
        bob.append("o", BSON("commitTransaction" << 1));
        BSONArrayBuilder mArr(bob.subarrayStart("m"));
        mArr.append(expectedMeta1.toBSON());
        mArr.append(expectedMeta2.toBSON());
        mArr.done();
        return bob.obj();
    }();

    const auto entry = unittest::assertGet(DurableOplogEntry::parse(oplogEntryBson));
    const auto& parsedSizeMetadata = entry.getSizeMetadata();
    ASSERT_TRUE(parsedSizeMetadata.has_value());
    const auto* parsedMultiOpSizeMetadata =
        std::get_if<std::vector<MultiOpSizeMetadata>>(&parsedSizeMetadata.value());
    ASSERT_NE(parsedMultiOpSizeMetadata, nullptr);
    ASSERT_EQ(parsedMultiOpSizeMetadata->size(), 2u);

    EXPECT_EQ(expectedMeta1.getUuid(), (*parsedMultiOpSizeMetadata)[0].getUuid());
    EXPECT_EQ(expectedMeta1.getSz(), (*parsedMultiOpSizeMetadata)[0].getSz());
    EXPECT_EQ(expectedMeta1.getCt(), (*parsedMultiOpSizeMetadata)[0].getCt());
    ASSERT_TRUE((*parsedMultiOpSizeMetadata)[0].getH().has_value());
    EXPECT_EQ(expectedHash, *(*parsedMultiOpSizeMetadata)[0].getH());

    EXPECT_EQ(expectedMeta2.getUuid(), (*parsedMultiOpSizeMetadata)[1].getUuid());
    EXPECT_EQ(expectedMeta2.getSz(), (*parsedMultiOpSizeMetadata)[1].getSz());
    EXPECT_EQ(expectedMeta2.getCt(), (*parsedMultiOpSizeMetadata)[1].getCt());
    EXPECT_FALSE((*parsedMultiOpSizeMetadata)[1].getH().has_value());
}

TEST_F(OplogEntryTest, SizeMetadataMultiOpEmptyArray) {
    const BSONObj oplogEntryBson = [&] {
        BSONObjBuilder bob;
        bob.append("ts", Timestamp(1, 1));
        bob.append("t", 1LL);
        bob.append("op", "c");
        bob.append("ns", nss.ns_forTest());
        bob.append("wall", Date_t());
        bob.append("o", BSON("commitTransaction" << 1));
        BSONArrayBuilder mArr(bob.subarrayStart("m"));
        mArr.done();
        return bob.obj();
    }();

    const auto entry = unittest::assertGet(DurableOplogEntry::parse(oplogEntryBson));
    const auto& parsedSizeMetadata = entry.getSizeMetadata();
    ASSERT_TRUE(parsedSizeMetadata.has_value());
    const auto* parsedMultiOpSizeMetadata =
        std::get_if<std::vector<MultiOpSizeMetadata>>(&parsedSizeMetadata.value());
    ASSERT_NE(parsedMultiOpSizeMetadata, nullptr);
    ASSERT_EQ(parsedMultiOpSizeMetadata->size(), 0);
}

// -------- The new-primary no-op's announced Replicated RecordIds group --------

OplogEntry makeNoopEntry(const BSONObj& o) {
    BSONObjBuilder bob;
    bob.appendElements(OpTime({Seconds(10), 1}, 1LL).toBSON());
    bob.append("v", OplogEntry::kOplogVersion);
    bob.append("op", "n");
    bob.append("ns", "");
    bob.append("wall", Date_t());
    bob.append("o", o);
    return unittest::assertGet(OplogEntry::parse(bob.obj()));
}

// Builds a new-primary no-op 'o' whose 'recordIdsGroup' is the given sub-object.
BSONObj newPrimaryO(const BSONObj& recordIdsGroup) {
    return BSON("msg" << "new primary" << "recordIdsGroup" << recordIdsGroup);
}

// Builds a 'recordIdsGroup' sub-object with a valid groupId and the given foundingOpTime.
BSONObj groupWithFoundingOpTime(const BSONObj& foundingOpTime) {
    BSONObjBuilder bob;
    UUID::gen().appendToBuilder(&bob, "groupId");
    bob.append("foundingOpTime", foundingOpTime);
    return bob.obj();
}

TEST(OplogEntryNewPrimaryRecordIdsGroupTest, AnnouncedGroupIsReturned) {
    const RecordIdsGroupMembership expected{UUID::gen(), OpTime({Seconds(10), 1}, 3LL)};
    BSONObjBuilder group;
    expected.groupId.appendToBuilder(&group, "groupId");
    group.append("foundingOpTime", expected.foundingOpTime.toBSON());

    auto entry = makeNoopEntry(newPrimaryO(group.obj()));
    EXPECT_TRUE(entry.isNewPrimaryNoop());
    EXPECT_EQ(entry.getNewPrimaryRecordIdsGroup(), expected);
}

TEST(OplogEntryNewPrimaryRecordIdsGroupTest, GrouplessPrimaryAnnouncesNoGroup) {
    auto entry = makeNoopEntry(BSON("msg" << "new primary"));
    EXPECT_TRUE(entry.isNewPrimaryNoop());
    EXPECT_FALSE(entry.getNewPrimaryRecordIdsGroup());
}

TEST(OplogEntryNewPrimaryRecordIdsGroupTest, OnlyNewPrimaryNoopsAnnounce) {
    // Other no-op writers, e.g. appendOplogNote, put arbitrary objects in 'o'. A field that happens
    // to share the name is not an announcement unless the entry is the new-primary no-op.
    auto entry = makeNoopEntry(
        BSON("msg" << "periodic noop" << "recordIdsGroup"
                   << groupWithFoundingOpTime(OpTime({Seconds(10), 1}, 3LL).toBSON())));
    EXPECT_FALSE(entry.isNewPrimaryNoop());
    EXPECT_FALSE(entry.getNewPrimaryRecordIdsGroup());
}

void assertRejectedAsMalformed(const BSONObj& o, int expectedCode) {
    ASSERT_THROWS_CODE(NewPrimaryNoopObject::parse(o, IDLParserContext("NewPrimaryNoopObject")),
                       DBException,
                       expectedCode);
}

TEST(OplogEntryNewPrimaryRecordIdsGroupTest, MalformedRecordIdsGroupIsTreatedAsGroupless) {
    auto entry = makeNoopEntry(newPrimaryO(BSON("groupId" << UUID::gen())));
    EXPECT_TRUE(entry.isNewPrimaryNoop());
    EXPECT_FALSE(entry.getNewPrimaryRecordIdsGroup());
}

TEST(OplogEntryNewPrimaryRecordIdsGroupTest, MalformedRecordIdsGroupIsRejected) {
    // Not an object.
    assertRejectedAsMalformed(BSON("msg" << "new primary" << "recordIdsGroup" << 5),
                              ErrorCodes::TypeMismatch);
    // Group membership is the (groupId, foundingOpTime) pair, so a half-announced group is
    // rejected.
    assertRejectedAsMalformed(newPrimaryO(BSON("groupId" << UUID::gen())),
                              ErrorCodes::IDLFailedToParse);
    assertRejectedAsMalformed(
        newPrimaryO(BSON("foundingOpTime" << OpTime({Seconds(10), 1}, 3LL).toBSON())),
        ErrorCodes::IDLFailedToParse);
}

TEST(OplogEntryNewPrimaryRecordIdsGroupTest, MalformedGroupIdIsRejected) {
    const auto foundingOpTime = OpTime({Seconds(10), 1}, 3LL).toBSON();
    assertRejectedAsMalformed(
        newPrimaryO(BSON("groupId" << "not-a-uuid" << "foundingOpTime" << foundingOpTime)),
        ErrorCodes::TypeMismatch);
    // A 16-byte binData that is not of the UUID subtype.
    const std::array<char, 16> bytes{};
    assertRejectedAsMalformed(
        newPrimaryO(BSON("groupId" << BSONBinData(bytes.data(), bytes.size(), BinDataGeneral)
                                   << "foundingOpTime" << foundingOpTime)),
        ErrorCodes::TypeMismatch);
}

TEST(OplogEntryNewPrimaryRecordIdsGroupTest, MalformedFoundingOpTimeIsRejected) {
    const auto withFoundingOpTime = [](const BSONObj& foundingOpTime) {
        return newPrimaryO(groupWithFoundingOpTime(foundingOpTime));
    };

    // Not an object.
    BSONObjBuilder notAnObject;
    UUID::gen().appendToBuilder(&notAnObject, "groupId");
    notAnObject.append("foundingOpTime", 5);
    assertRejectedAsMalformed(newPrimaryO(notAnObject.obj()), 10065);
    // No timestamp.
    assertRejectedAsMalformed(withFoundingOpTime(BSON("t" << 3LL)), ErrorCodes::IDLFailedToParse);
    // A timestamp of the wrong type.
    assertRejectedAsMalformed(withFoundingOpTime(BSON("ts" << "x" << "t" << 3LL)),
                              ErrorCodes::TypeMismatch);
    // No real term: missing, null or undefined (which OpTime parsing alone would default), or
    // explicitly the uninitialized term.
    assertRejectedAsMalformed(withFoundingOpTime(BSON("ts" << Timestamp(10, 1))),
                              ErrorCodes::BadValue);
    assertRejectedAsMalformed(withFoundingOpTime(BSON("ts" << Timestamp(10, 1) << "t" << BSONNULL)),
                              ErrorCodes::BadValue);
    assertRejectedAsMalformed(
        withFoundingOpTime(BSON("ts" << Timestamp(10, 1) << "t" << BSONUndefined)),
        ErrorCodes::BadValue);
    assertRejectedAsMalformed(
        withFoundingOpTime(BSON("ts" << Timestamp(10, 1) << "t" << OpTime::kUninitializedTerm)),
        ErrorCodes::BadValue);
}

}  // namespace
}  // namespace repl
}  // namespace mongo
