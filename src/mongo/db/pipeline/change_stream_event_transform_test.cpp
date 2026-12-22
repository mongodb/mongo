// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/pipeline/change_stream_event_transform.h"

#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/json.h"
#include "mongo/bson/timestamp.h"
#include "mongo/db/database_name.h"
#include "mongo/db/exec/document_value/document.h"
#include "mongo/db/exec/document_value/document_value_test_util.h"
#include "mongo/db/exec/document_value/value.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/pipeline/change_stream_test_helpers.h"
#include "mongo/db/pipeline/document_source_change_stream.h"
#include "mongo/db/pipeline/expression_context_for_test.h"
#include "mongo/db/repl/oplog_entry.h"
#include "mongo/db/repl/oplog_entry_gen.h"
#include "mongo/db/repl/oplog_entry_test_helpers.h"
#include "mongo/db/repl/optime.h"
#include "mongo/db/tenant_id.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/intrusive_counter.h"
#include "mongo/util/time_support.h"

#include <string>
#include <vector>

#include <boost/none.hpp>
#include <boost/smart_ptr/intrusive_ptr.hpp>

namespace mongo {
namespace {
using namespace std::literals::string_view_literals;
using namespace change_stream_test_helper;

repl::MutableOplogEntry buildMovePrimaryOplogEntry(OperationContext* opCtx,
                                                   const DatabaseName& dbName,
                                                   const ShardId& oldPrimary,
                                                   const ShardId& newPrimary) {
    repl::MutableOplogEntry oplogEntry;
    const auto dbNameStr =
        DatabaseNameUtil::serialize(dbName, SerializationContext::stateDefault());

    oplogEntry.setOpType(repl::OpTypeEnum::kNoop);
    oplogEntry.setNss(NamespaceString(dbName));
    oplogEntry.setObject(BSON("msg" << BSON("movePrimary" << dbNameStr)));
    oplogEntry.setObject2(
        BSON("movePrimary" << dbNameStr << "from" << oldPrimary << "to" << newPrimary));
    oplogEntry.setOpTime(repl::OpTime(kDefaultTs, 0));
    oplogEntry.setWallClockTime(Date_t());

    return oplogEntry;
}

repl::OplogEntry buildUpgradeDowngradeViewlessTimeseriesOplogEntry(const NamespaceString& collNss,
                                                                   bool isUpgrade) {
    repl::MutableOplogEntry oplogEntry;

    const auto commandNss = NamespaceString::makeCommandNamespace(collNss.dbName());

    oplogEntry.setOpType(repl::OpTypeEnum::kCommand);
    oplogEntry.setNss(commandNss);
    oplogEntry.setUuid(testUuid());
    oplogEntry.setObject(BSON("upgradeDowngradeViewlessTimeseries" << collNss.coll() << "isUpgrade"
                                                                   << isUpgrade));  // o
    oplogEntry.setOpTime(repl::OpTime(kDefaultTs, 0));
    oplogEntry.setWallClockTime(Date_t());

    return repl::OplogEntry(oplogEntry.toBSON());
}

Document applyTransformation(const repl::OplogEntry& oplogEntry,
                             NamespaceString ns = nss,
                             const std::vector<std::string>& supportedEvents = {}) {
    const auto oplogDoc = Document(oplogEntry.getEntry().toBSON());
    DocumentSourceChangeStreamSpec spec;
    spec.setStartAtOperationTime(kDefaultTs);
    spec.setSupportedEvents(supportedEvents);
    spec.setShowExpandedEvents(true);

    ChangeStreamEventTransformer transformer(make_intrusive<ExpressionContextForTest>(ns), spec);
    return transformer.applyTransformation(oplogDoc);
}

TEST(ChangeStreamEventTransformTest, TestDefaultUpdateTransform) {
    const auto documentKey = Document{{"x", 1}, {"y", 1}};
    auto updateField =
        makeOplogEntry(repl::OpTypeEnum::kUpdate,                                 // op type
                       nss,                                                       // namespace
                       BSON("$v" << 2 << "diff" << BSON("u" << BSON("y" << 2))),  // o
                       testUuid(),                                                // uuid
                       boost::none,                                               // fromMigrate
                       documentKey.toBson());                                     // o2

    // Update fields
    Document expectedUpdateField{
        {DocumentSourceChangeStream::kIdField,
         makeResumeToken(kDefaultTs,
                         testUuid(),
                         Value(documentKey),
                         DocumentSourceChangeStream::kUpdateOpType)},
        {DocumentSourceChangeStream::kOperationTypeField,
         DocumentSourceChangeStream::kUpdateOpType},
        {DocumentSourceChangeStream::kClusterTimeField, kDefaultTs},
        {DocumentSourceChangeStream::kCollectionUuidField, testUuid()},
        {DocumentSourceChangeStream::kWallTimeField, Date_t()},
        {DocumentSourceChangeStream::kNamespaceField,
         Document{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
        {DocumentSourceChangeStream::kDocumentKeyField, documentKey},
        {
            "updateDescription",
            Document{{"updatedFields", Document{{"y", 2}}},
                     {"removedFields", std::vector<Value>()},
                     {"truncatedArrays", std::vector<Value>()},
                     {"disambiguatedPaths", Document{}}},
        },
    };

    ASSERT_DOCUMENT_EQ(applyTransformation(updateField), expectedUpdateField);
}

TEST(ChangeStreamEventTransformTest, TestCreateCollectionTransform) {
    const NamespaceString nss =
        NamespaceString::createNamespaceString_forTest(boost::none, "testDB.coll.name");
    // Namespace for the command, i.e. "testDB.$cmd".
    const NamespaceString commandNss = NamespaceString::makeCommandNamespace(nss.dbName());
    const auto opDescription = Value(fromjson("{idIndex: {v: 2, key: {_id: 1}, name: '_id_'}}"));
    const auto idIndex = Value(fromjson("{v: 2, key: {_id: 1}, name: '_id_'}"));
    auto oplogEntry = makeOplogEntry(repl::OpTypeEnum::kCommand,  // op type
                                     commandNss,                  // namespace
                                     BSON("create" << nss.coll() << "idIndex" << idIndex),  // o
                                     testUuid(),                                            // uuid
                                     boost::none,   // fromMigrate
                                     boost::none);  // o2

    Document expectedDoc{
        {DocumentSourceChangeStream::kIdField,
         makeResumeToken(
             kDefaultTs, testUuid(), opDescription, DocumentSourceChangeStream::kCreateOpType)},
        {DocumentSourceChangeStream::kOperationTypeField,
         DocumentSourceChangeStream::kCreateOpType},
        {DocumentSourceChangeStream::kClusterTimeField, kDefaultTs},
        {DocumentSourceChangeStream::kCollectionUuidField, testUuid()},
        {DocumentSourceChangeStream::kWallTimeField, Date_t()},
        {DocumentSourceChangeStream::kNamespaceField,
         Document{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
        {DocumentSourceChangeStream::kOperationDescriptionField, opDescription},
        {DocumentSourceChangeStream::kNsTypeField, "collection"sv}};

    ASSERT_DOCUMENT_EQ(applyTransformation(oplogEntry), expectedDoc);
}

TEST(ChangeStreamEventTransformTest, TestCreateCollectionTransformStripsRecordIdsReplicated) {
    const NamespaceString nss =
        NamespaceString::createNamespaceString_forTest(boost::none, "testDB.coll.name");
    // Namespace for the command, i.e. "testDB.$cmd".
    const NamespaceString commandNss = NamespaceString::makeCommandNamespace(nss.dbName());
    const auto opDescription = Value(fromjson("{idIndex: {v: 2, key: {_id: 1}, name: '_id_'}}"));
    const auto idIndex = Value(fromjson("{v: 2, key: {_id: 1}, name: '_id_'}"));
    auto oplogEntry = makeOplogEntry(
        repl::OpTypeEnum::kCommand,  // op type
        commandNss,                  // namespace
        BSON("create" << nss.coll() << "idIndex" << idIndex << "recordIdsReplicated" << true),  // o
        testUuid(),    // uuid
        boost::none,   // fromMigrate
        boost::none);  // o2

    // 'recordIdsReplicated' is internal and must not show up in 'operationDescription'.
    Document expectedDoc{
        {DocumentSourceChangeStream::kIdField,
         makeResumeToken(
             kDefaultTs, testUuid(), opDescription, DocumentSourceChangeStream::kCreateOpType)},
        {DocumentSourceChangeStream::kOperationTypeField,
         DocumentSourceChangeStream::kCreateOpType},
        {DocumentSourceChangeStream::kClusterTimeField, kDefaultTs},
        {DocumentSourceChangeStream::kCollectionUuidField, testUuid()},
        {DocumentSourceChangeStream::kWallTimeField, Date_t()},
        {DocumentSourceChangeStream::kNamespaceField,
         Document{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
        {DocumentSourceChangeStream::kOperationDescriptionField, opDescription},
        {DocumentSourceChangeStream::kNsTypeField, "collection"sv}};

    ASSERT_DOCUMENT_EQ(applyTransformation(oplogEntry), expectedDoc);
}

TEST(ChangeStreamEventTransformTest, TestCreateIndexTransform) {
    const NamespaceString nss =
        NamespaceString::createNamespaceString_forTest(boost::none, "testDB.coll.name");
    // Namespace for the command, i.e. "testDB.$cmd".
    const NamespaceString commandNss = NamespaceString::makeCommandNamespace(nss.dbName());
    const auto opDescription = Value(fromjson("{indexes: [{v: 2, key: {a: 1}, name: 'a_1'}]}"));
    auto oplogEntry = makeOplogEntry(repl::OpTypeEnum::kCommand,  // op type
                                     commandNss,                  // namespace
                                     BSON("createIndexes" << nss.coll() << "v" << 2 << "key"
                                                          << BSON("a" << 1) << "name"
                                                          << "a_1"),  // o
                                     testUuid(),                      // uuid
                                     boost::none,                     // fromMigrate
                                     boost::none);                    // o2

    Document expectedDoc{{DocumentSourceChangeStream::kIdField,
                          makeResumeToken(kDefaultTs,
                                          testUuid(),
                                          opDescription,
                                          DocumentSourceChangeStream::kCreateIndexesOpType)},
                         {DocumentSourceChangeStream::kOperationTypeField,
                          DocumentSourceChangeStream::kCreateIndexesOpType},
                         {DocumentSourceChangeStream::kClusterTimeField, kDefaultTs},
                         {DocumentSourceChangeStream::kCollectionUuidField, testUuid()},
                         {DocumentSourceChangeStream::kWallTimeField, Date_t()},
                         {DocumentSourceChangeStream::kNamespaceField,
                          Document{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
                         {DocumentSourceChangeStream::kOperationDescriptionField, opDescription}};

    ASSERT_DOCUMENT_EQ(applyTransformation(oplogEntry), expectedDoc);
}

TEST(ChangeStreamEventTransformTest, TestCreateViewTransform) {
    const NamespaceString systemViewNss = NamespaceString::makeSystemDotViewsNamespace(
        DatabaseName::createDatabaseName_forTest(boost::none, "viewDB"));
    const NamespaceString viewNss =
        NamespaceString::createNamespaceString_forTest(boost::none, "viewDB.view.name");
    const auto viewPipeline =
        Value(fromjson("[{$match: {field: 'value'}}, {$project: {field: 1}}]"));
    const auto opDescription = Document{{"viewOn", "baseColl"sv}, {"pipeline", viewPipeline}};
    auto oplogEntry = makeOplogEntry(repl::OpTypeEnum::kInsert,  // op type
                                     systemViewNss,              // namespace
                                     BSON("_id" << viewNss.toString_forTest() << "viewOn"
                                                << "baseColl"
                                                << "pipeline" << viewPipeline),  // o
                                     testUuid(),                                 // uuid
                                     boost::none,                                // fromMigrate
                                     boost::none);                               // o2

    Document expectedDoc{
        {DocumentSourceChangeStream::kIdField,
         makeResumeToken(
             kDefaultTs, testUuid(), opDescription, DocumentSourceChangeStream::kCreateOpType)},
        {DocumentSourceChangeStream::kOperationTypeField,
         DocumentSourceChangeStream::kCreateOpType},
        {DocumentSourceChangeStream::kClusterTimeField, kDefaultTs},
        {DocumentSourceChangeStream::kWallTimeField, Date_t()},
        {DocumentSourceChangeStream::kNamespaceField,
         Document{{"db", viewNss.db_forTest()}, {"coll", viewNss.coll()}}},
        {DocumentSourceChangeStream::kOperationDescriptionField, opDescription},
        {DocumentSourceChangeStream::kNsTypeField, "view"sv}};

    ASSERT_DOCUMENT_EQ(
        applyTransformation(oplogEntry,
                            NamespaceString::makeCollectionlessAggregateNSS(
                                DatabaseName::createDatabaseName_forTest(boost::none, "viewDB"))),
        expectedDoc);
}

TEST(ChangeStreamEventTransformTest, TestCreateTimeseriesTransform) {
    const NamespaceString systemViewNss = NamespaceString::makeSystemDotViewsNamespace(
        DatabaseName::createDatabaseName_forTest(boost::none, "timeseriesDB"));
    const NamespaceString collNss =
        NamespaceString::createNamespaceString_forTest("timeseriesDB"sv, "timeseriesColl"sv);
    const NamespaceString viewNss = collNss.makeTimeseriesBucketsNamespace();
    const auto viewPipeline = Value(
        fromjson("[{_internalUnpackBucket: {timeField: 'time', bucketMaxSpanSeconds: 3600}}]"));
    const auto opDescription = Document{{"viewOn", viewNss.coll()}, {"pipeline", viewPipeline}};
    auto oplogEntry = makeOplogEntry(
        repl::OpTypeEnum::kInsert,  // op type
        NamespaceString::makeSystemDotViewsNamespace(
            DatabaseName::createDatabaseName_forTest(boost::none, "timeseriesDB"sv)),  // namespace
        BSON("_id" << collNss.toString_forTest() << "viewOn" << viewNss.coll() << "pipeline"
                   << viewPipeline),  // o
        testUuid(),                   // uuid
        boost::none,                  // fromMigrate
        BSON("_id" << collNss.toString_forTest()));

    Document expectedDoc{
        {DocumentSourceChangeStream::kIdField,
         makeResumeToken(
             kDefaultTs, testUuid(), opDescription, DocumentSourceChangeStream::kCreateOpType)},
        {DocumentSourceChangeStream::kOperationTypeField,
         DocumentSourceChangeStream::kCreateOpType},
        {DocumentSourceChangeStream::kClusterTimeField, kDefaultTs},
        {DocumentSourceChangeStream::kWallTimeField, Date_t()},
        {DocumentSourceChangeStream::kNamespaceField,
         Document{{"db", viewNss.db_forTest()}, {"coll", collNss.coll()}}},
        {DocumentSourceChangeStream::kOperationDescriptionField, opDescription},
        {DocumentSourceChangeStream::kNsTypeField, "timeseries"sv}};

    ASSERT_DOCUMENT_EQ(applyTransformation(oplogEntry,
                                           NamespaceString::makeCollectionlessAggregateNSS(
                                               DatabaseName::createDatabaseName_forTest(
                                                   boost::none, "timeseriesDB"))),
                       expectedDoc);
}

TEST(
    ChangeStreamEventTransformTest,
    Given_CreateTimeseriesCollectionEvent_When_ApplyingTransformation_Then_CollectionTypeIsTimeseries) {
    const NamespaceString nss =
        NamespaceString::createNamespaceString_forTest(boost::none, "testDB.coll.name");
    auto serviceContext = std::make_unique<QueryTestServiceContext>();
    auto opCtx = serviceContext->makeOperationContext();
    auto oplogEntry =
        makeOplogEntry(repl::OpTypeEnum::kCommand,  // op type
                       nss,                         // namespace
                       BSON("create" << nss.coll() << "timeseries"
                                     << BSON("timeField" << "time"
                                                         << "metaField"
                                                         << "meta"
                                                         << "granularity"
                                                         << "seconds"
                                                         << "bucketMaxSpanSeconds" << 3600)),  // o
                       testUuid(),    // uuid
                       boost::none,   // fromMigrate
                       boost::none);  // o2
    Document resultDoc = applyTransformation(oplogEntry, nss);

    ASSERT_EQ(resultDoc[DocumentSourceChangeStream::kNsTypeField].getStringData(), "timeseries"sv);
}

TEST(ChangeStreamEventTransformTest, TestCreateViewOnSingleCollection) {
    const NamespaceString systemViewNss = NamespaceString::makeSystemDotViewsNamespace(
        DatabaseName::createDatabaseName_forTest(boost::none, "viewDB"));
    const NamespaceString viewNss =
        NamespaceString::createNamespaceString_forTest(boost::none, "viewDB.view.name");
    const auto viewPipeline =
        Value(fromjson("[{$match: {field: 'value'}}, {$project: {field: 1}}]"));
    const auto document = BSON("_id" << viewNss.toString_forTest() << "viewOn"
                                     << "baseColl"
                                     << "pipeline" << viewPipeline);
    const auto documentKey = Value(Document{{"_id", document["_id"]}});
    auto oplogEntry = makeOplogEntry(repl::OpTypeEnum::kInsert,  // op type
                                     systemViewNss,              // namespace
                                     document,                   // o
                                     testUuid(),                 // uuid
                                     boost::none,                // fromMigrate
                                     boost::none);               // o2

    Document expectedDoc{
        {DocumentSourceChangeStream::kIdField,
         makeResumeToken(
             kDefaultTs, testUuid(), documentKey, DocumentSourceChangeStream::kInsertOpType)},
        {DocumentSourceChangeStream::kOperationTypeField,
         DocumentSourceChangeStream::kInsertOpType},
        {DocumentSourceChangeStream::kClusterTimeField, kDefaultTs},
        {DocumentSourceChangeStream::kCollectionUuidField, testUuid()},
        {DocumentSourceChangeStream::kWallTimeField, Date_t()},
        {DocumentSourceChangeStream::kFullDocumentField, Document(document)},
        {DocumentSourceChangeStream::kNamespaceField,
         Document{{"db", systemViewNss.db_forTest()}, {"coll", systemViewNss.coll()}}},
        {DocumentSourceChangeStream::kDocumentKeyField, documentKey}};

    ASSERT_DOCUMENT_EQ(applyTransformation(oplogEntry), expectedDoc);
}

TEST(ChangeStreamEventTransformTest,
     Given_NoopOplogEntry_When_CallingTransform_Then_FieldsAreNotCopied) {
    const NamespaceString nss =
        NamespaceString::createNamespaceString_forTest(boost::none, "testDB.coll.name");

    // Create a noop oplog entry that represents a 'shardCollection' event.
    repl::MutableOplogEntry oplogEntry;
    oplogEntry.setOpType(repl::OpTypeEnum::kNoop);
    oplogEntry.setNss(nss);
    oplogEntry.setObject(BSON("msg" << BSON("shardCollection" << nss.toString_forTest())));
    oplogEntry.setObject2(BSON("shardCollection" << nss.toString_forTest() << "key"
                                                 << BSON("x" << 1) << "unique" << false));
    oplogEntry.setOpTime(repl::OpTime(kDefaultTs, 0));
    oplogEntry.setWallClockTime(Date_t());

    // Expect fields from the oplog entry to be present in the 'operationDescription' field.
    Document expectedDoc{
        {DocumentSourceChangeStream::kIdField,
         makeResumeToken(kDefaultTs,
                         Value(),
                         Document{{"key", Document{{"x", 1}}}, {"unique", false}},
                         DocumentSourceChangeStream::kShardCollectionOpType)},
        {DocumentSourceChangeStream::kOperationTypeField,
         DocumentSourceChangeStream::kShardCollectionOpType},
        {DocumentSourceChangeStream::kClusterTimeField, kDefaultTs},
        {DocumentSourceChangeStream::kWallTimeField, Date_t()},
        {DocumentSourceChangeStream::kNamespaceField,
         Document{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
        {DocumentSourceChangeStream::kOperationDescriptionField,
         Document{{"key", Document{{"x", 1}}}, {"unique", false}}},
    };

    repl::OplogEntry immutableEntry(oplogEntry.toBSON());
    ASSERT_DOCUMENT_EQ(applyTransformation(immutableEntry, nss), expectedDoc);
}

TEST(
    ChangeStreamEventTransformTest,
    Given_NoopOplogEntryWhichIsNotBuiltIn_When_CallingTransform_Then_OperationDescriptionIsPresent) {
    const NamespaceString nss =
        NamespaceString::createNamespaceString_forTest(boost::none, "testDB.coll.name");
    auto serviceContext = std::make_unique<QueryTestServiceContext>();
    auto opCtx = serviceContext->makeOperationContext();
    auto oplogEntry = buildMovePrimaryOplogEntry(
        opCtx.get(), nss.dbName(), ShardId("oldPrimary"), ShardId("newPrimary"));
    auto opDescription = Document{{
        {"from"sv, "oldPrimary"sv},
        {"to"sv, "newPrimary"sv},
    }};

    Document expectedDoc{
        {DocumentSourceChangeStream::kIdField,
         makeResumeToken(kDefaultTs, Value(), opDescription, "movePrimary")},
        {DocumentSourceChangeStream::kOperationTypeField, "movePrimary"sv},
        {DocumentSourceChangeStream::kClusterTimeField, kDefaultTs},
        {DocumentSourceChangeStream::kWallTimeField, Date_t()},
        {DocumentSourceChangeStream::kNamespaceField, Document{{"db", nss.db_forTest()}}},
        {DocumentSourceChangeStream::kOperationDescriptionField, opDescription}};

    repl::OplogEntry immutableEntry(oplogEntry.toBSON());
    ASSERT_DOCUMENT_EQ(applyTransformation(immutableEntry, nss, {"movePrimary"}), expectedDoc);
}

TEST(ChangeStreamEventTransformTest,
     Given_EndOfTransactionNoopWithoutTransactionIdentity_Then_FieldsAreOmitted) {
    const NamespaceString nss =
        NamespaceString::createNamespaceString_forTest(boost::none, "testDB.coll.name");

    // A malformed 'o2.endOfTransaction' entry that omits 'lsid' and 'txnNumber'. The transform must
    // tolerate the missing identity rather than failing the stream with an invariant.
    repl::MutableOplogEntry oplogEntry;
    oplogEntry.setOpType(repl::OpTypeEnum::kNoop);
    oplogEntry.setNss(nss);
    oplogEntry.setObject(BSON("msg" << BSON("endOfTransaction" << 1)));
    oplogEntry.setObject2(BSON("endOfTransaction" << BSON_ARRAY(nss.toString_forTest())));
    oplogEntry.setOpTime(repl::OpTime(kDefaultTs, 0));
    oplogEntry.setWallClockTime(Date_t());

    auto event = applyTransformation(repl::OplogEntry(oplogEntry.toBSON()), nss);
    ASSERT_EQ(event[DocumentSourceChangeStream::kOperationTypeField].getStringData(),
              DocumentSourceChangeStream::kEndOfTransactionOpType);
    ASSERT(event[DocumentSourceChangeStream::kLsidField].missing());
    ASSERT(event[DocumentSourceChangeStream::kTxnNumberField].missing());
}

TEST(ChangeStreamEventTransformTest,
     Given_EndOfTransactionNoopWithWrongTypeTransactionIdentity_Then_CleanError) {
    const NamespaceString nss =
        NamespaceString::createNamespaceString_forTest(boost::none, "testDB.coll.name");

    // A present but wrongly typed 'lsid' yields the generic change-stream type error rather than an
    // invariant failure.
    repl::MutableOplogEntry oplogEntry;
    oplogEntry.setOpType(repl::OpTypeEnum::kNoop);
    oplogEntry.setNss(nss);
    oplogEntry.setObject(BSON("msg" << BSON("endOfTransaction" << 1)));
    oplogEntry.setObject2(BSON("endOfTransaction" << BSON_ARRAY(nss.toString_forTest()) << "lsid"
                                                  << "not-an-object"));
    oplogEntry.setOpTime(repl::OpTime(kDefaultTs, 0));
    oplogEntry.setWallClockTime(Date_t());

    ASSERT_THROWS_CODE(
        applyTransformation(repl::OplogEntry(oplogEntry.toBSON()), nss), DBException, 40532);
}

DEATH_TEST_REGEX(ChangeStreamEventTransformDeathTest,
                 TestInvalidCommand,
                 "Tripwire assertion.*11352605.*Unsupported command type") {

    // "applyOps" oplog entry types are not supported by the event transformer.
    Document unsupportedCommandType{
        {"applyOps", Value{std::vector<Document>{}}},
        {"prepare", true},
    };

    auto oplogEntry = makeOplogEntry(repl::OpTypeEnum::kCommand,
                                     nss.getCommandNS(),
                                     unsupportedCommandType.toBson(),
                                     testUuid(),
                                     boost::none,  // fromMigrate
                                     boost::none   // o2 field
    );

    applyTransformation(oplogEntry);
}

DEATH_TEST_REGEX(ChangeStreamEventTransformDeathTest,
                 TestInvalidNoop,
                 "Tripwire assertion.*11352601") {
    const NamespaceString nss =
        NamespaceString::createNamespaceString_forTest(boost::none, "testDB.coll.name");

    auto o2Field = Document{{"unsupported_event", nss.toString_forTest()}};
    auto oplogEntry = makeOplogEntry(repl::OpTypeEnum::kNoop,
                                     nss,
                                     BSONObj(),
                                     testUuid(),
                                     boost::none,  // fromMigrate
                                     o2Field.toBson());

    // Applying the transform on invalid Noop should throw a TAssert.
    applyTransformation(oplogEntry);
}

DEATH_TEST_REGEX(ChangeStreamEventTransformDeathTest,
                 TestUnexpectedContainerInsert,
                 "Tripwire assertion.*11888300") {
    // Container insert ("ci") oplog type is not supported by the event transformer.
    auto oplogEntry =
        repl::makeContainerInsertOplogEntry(repl::OpTime(Timestamp(10, 10), /*term=*/1),
                                            "containerIdent"sv,
                                            1LL,
                                            BSONBinData("V", 1, BinDataGeneral));

    // This will tassert in the event transformer, because it does not expect a 'ci' oplog entry.
    ASSERT_THROWS_CODE(applyTransformation(oplogEntry), AssertionException, 11888300);
}

DEATH_TEST_REGEX(ChangeStreamEventTransformDeathTest,
                 TestUnexpectedContainerUpdate,
                 "Tripwire assertion.*12178900") {
    // Container update ("cu") oplog type is not supported by the event transformer.
    auto oplogEntry =
        repl::makeContainerUpdateOplogEntry(repl::OpTime(Timestamp(10, 10), /*term=*/1),
                                            "containerIdent"sv,
                                            1LL,
                                            BSONBinData("V", 1, BinDataGeneral));

    // This will tassert in the event transformer, because it does not expect a 'cu' oplog entry.
    ASSERT_THROWS_CODE(applyTransformation(oplogEntry), AssertionException, 12178900);
}

DEATH_TEST_REGEX(ChangeStreamEventTransformDeathTest,
                 TestUnexpectedContainerDelete,
                 "Tripwire assertion.*11888301") {
    // Container delete ("cd") oplog type is not supported by the event transformer.
    auto oplogEntry = repl::makeContainerDeleteOplogEntry(
        repl::OpTime(Timestamp(10, 10), /*term=*/1), "containerIdent"sv, 1LL);

    // This will tassert in the event transformer, because it does not expect a 'cd' oplog entry.
    ASSERT_THROWS_CODE(applyTransformation(oplogEntry), AssertionException, 11888301);
}

DEATH_TEST_REGEX(ChangeStreamEventTransformDeathTest,
                 TestUnexpectedKeyMaterial,
                 "Tripwire assertion.*11945200") {
    repl::MutableOplogEntry oplogEntry;
    oplogEntry.setOpType(repl::OpTypeEnum::kKeyMaterial);
    oplogEntry.setNss(NamespaceString());

    // Actual content here does not matter.
    oplogEntry.setObject(BSONObj());
    oplogEntry.setOpTime(repl::OpTime(kDefaultTs, 0));
    oplogEntry.setWallClockTime(Date_t());

    // This will tassert in the event transformer, because it does not expect a 'km' oplog entry.
    ASSERT_THROWS_CODE(
        applyTransformation(repl::OplogEntry(oplogEntry.toBSON())), AssertionException, 11945200);
}

DEATH_TEST_REGEX(ChangeStreamEventTransformDeathTest,
                 TestUnsupportedOplogEntryType,
                 "Tripwire assertion.*11352603.*Unsupported oplog entry type") {
    // Need to create an invalid oplog 'document' here, as 'repl::OplogEntry' validates its invalid
    // and cannot be created with an invalid "op" type.
    auto oplogDoc = Document{{"op", "unexpected"sv}, {"ns", nss.toString_forTest()}};

    // Cannot simply call 'applyTransformation()' here, because it expects a 'repl::OplogEntry'
    // parameter. Thus create the transformer manually here in order to execute it with an invalid
    // input 'Document'.
    DocumentSourceChangeStreamSpec spec;
    spec.setStartAtOperationTime(kDefaultTs);

    ChangeStreamEventTransformer transformer(make_intrusive<ExpressionContextForTest>(nss), spec);

    // Applying the transform on unsupported "applyOps" oplog entry should throw a TAssert.
    ASSERT_THROWS_CODE(transformer.applyTransformation(oplogDoc), AssertionException, 11352603);
}

DEATH_TEST_REGEX(ChangeStreamEventTransformDeathTest,
                 TestUnsupportedOplogEntryTypeForViewTransformer,
                 "Tripwire assertion.*11352603.*Unsupported oplog entry type") {
    // Need to create an invalid oplog 'document' here, as 'repl::OplogEntry' validates its invalid
    // and cannot be created with an invalid "op" type.
    const NamespaceString viewNss = NamespaceString::makeSystemDotViewsNamespace(
        DatabaseName::createDatabaseName_forTest(boost::none, "test"));
    auto oplogDoc = Document{{"op", "unexpected"sv}, {"ns", viewNss.toString_forTest()}};

    // Cannot simply call 'applyTransformation()' here, because it expects a 'repl::OplogEntry'
    // parameter. Thus create the transformer manually here in order to execute it with an invalid
    // input 'Document'.
    DocumentSourceChangeStreamSpec spec;
    spec.setStartAtOperationTime(kDefaultTs);

    // It is required that we have a non-collection change stream for the view event transformer to
    // get involved.
    const NamespaceString streamNss = NamespaceString::makeCollectionlessAggregateNSS(
        DatabaseName::createDatabaseName_forTest(boost::none, "testDB"));
    ChangeStreamEventTransformer transformer(make_intrusive<ExpressionContextForTest>(streamNss),
                                             spec);

    // Applying the transform on unsupported "applyOps" oplog entry should throw a TAssert.
    ASSERT_THROWS_CODE(transformer.applyTransformation(oplogDoc), AssertionException, 11352603);
}

TEST(
    ChangeStreamEventTransformTest,
    Given_UpgradeDowngradeViewlessTimeseriesOplogEntry_When_Transforming_Then_RenameCollectionEventWithRegularCollectionNameIsProduced) {
    const NamespaceString collNss =
        NamespaceString::createNamespaceString_forTest(boost::none, "timeseriesDB.tsColl");
    const NamespaceString bucketsNss = collNss.makeTimeseriesBucketsNamespace();

    auto opDescription = Document{
        {"to", BSON("db" << collNss.db_forTest() << "coll" << collNss.coll())},
    };
    auto immutableEntry = buildUpgradeDowngradeViewlessTimeseriesOplogEntry(collNss, true);

    Document expectedDoc{
        {DocumentSourceChangeStream::kRenameTargetNssField,
         Document{{"db", collNss.db_forTest()}, {"coll", collNss.coll()}}},
        {DocumentSourceChangeStream::kIdField,
         makeResumeToken(kDefaultTs, testUuid(), opDescription, "rename")},
        {DocumentSourceChangeStream::kOperationTypeField, "rename"sv},
        {DocumentSourceChangeStream::kClusterTimeField, kDefaultTs},
        {DocumentSourceChangeStream::kCollectionUuidField, testUuid()},
        {DocumentSourceChangeStream::kWallTimeField, Date_t()},
        {DocumentSourceChangeStream::kNamespaceField,
         Document{{"db", bucketsNss.db_forTest()}, {"coll", bucketsNss.coll()}}},
        {DocumentSourceChangeStream::kOperationDescriptionField,
         Document{BSON("to" << BSON("db" << collNss.db_forTest() << "coll" << collNss.coll()))}},
    };
    ASSERT_DOCUMENT_EQ(applyTransformation(immutableEntry, collNss), expectedDoc);
}

TEST(
    ChangeStreamEventTransformTest,
    Given_UpgradeDowngradeViewlessTimeseriesOplogEntry_When_Transforming_Then_RenameCollectionEventWithBucketsCollectionNameIsProduced) {
    const NamespaceString collNss =
        NamespaceString::createNamespaceString_forTest(boost::none, "timeseriesDB.tsColl");
    const NamespaceString bucketsNss = collNss.makeTimeseriesBucketsNamespace();

    auto opDescription = Document{
        {"to", BSON("db" << bucketsNss.db_forTest() << "coll" << bucketsNss.coll())},
    };
    auto immutableEntry = buildUpgradeDowngradeViewlessTimeseriesOplogEntry(collNss, false);

    Document expectedDoc{
        {DocumentSourceChangeStream::kRenameTargetNssField,
         Document{{"db", bucketsNss.db_forTest()}, {"coll", bucketsNss.coll()}}},
        {DocumentSourceChangeStream::kIdField,
         makeResumeToken(kDefaultTs, testUuid(), opDescription, "rename")},
        {DocumentSourceChangeStream::kOperationTypeField, "rename"sv},
        {DocumentSourceChangeStream::kClusterTimeField, kDefaultTs},
        {DocumentSourceChangeStream::kCollectionUuidField, testUuid()},
        {DocumentSourceChangeStream::kWallTimeField, Date_t()},
        {DocumentSourceChangeStream::kNamespaceField,
         Document{{"db", collNss.db_forTest()}, {"coll", collNss.coll()}}},
        {DocumentSourceChangeStream::kOperationDescriptionField,
         Document{
             BSON("to" << BSON("db" << bucketsNss.db_forTest() << "coll" << bucketsNss.coll()))}},
    };
    ASSERT_DOCUMENT_EQ(applyTransformation(immutableEntry, collNss), expectedDoc);
}

// Applies the default transformation with a caller-provided spec, without forcing
// 'showExpandedEvents' like the applyTransformation() helper above does.
Document applyTransformationWithSpec(const repl::OplogEntry& oplogEntry,
                                     DocumentSourceChangeStreamSpec spec) {
    spec.setStartAtOperationTime(kDefaultTs);
    ChangeStreamEventTransformer transformer(make_intrusive<ExpressionContextForTest>(nss), spec);
    return transformer.applyTransformation(Document(oplogEntry.getEntry().toBSON()));
}

repl::OplogEntry makeUpdateOplogEntry() {
    return makeOplogEntry(repl::OpTypeEnum::kUpdate,
                          nss,
                          BSON("$v" << 2 << "diff" << BSON("u" << BSON("y" << 2))),  // o
                          testUuid(),
                          boost::none,                  // fromMigrate
                          BSON("x" << 1 << "y" << 1));  // o2
}

TEST(ChangeStreamEventTransformTest, MatchCollectionUUIDForUpdateLookupEmitsCollectionUUID) {
    DocumentSourceChangeStreamSpec spec;
    spec.setFullDocument(FullDocumentModeEnum::kUpdateLookup);
    spec.setMatchCollectionUUIDForUpdateLookup(true);

    auto event = applyTransformationWithSpec(makeUpdateOplogEntry(), spec);
    ASSERT_VALUE_EQ(event[DocumentSourceChangeStream::kCollectionUuidField], Value(testUuid()));
}

TEST(ChangeStreamEventTransformTest, UpdateLookupWithoutMatchCollectionUUIDOmitsCollectionUUID) {
    DocumentSourceChangeStreamSpec spec;
    spec.setFullDocument(FullDocumentModeEnum::kUpdateLookup);

    auto event = applyTransformationWithSpec(makeUpdateOplogEntry(), spec);
    ASSERT_TRUE(event[DocumentSourceChangeStream::kCollectionUuidField].missing());
}

TEST(ChangeStreamEventTransformTest, MatchCollectionUUIDForUpdateLookupOmitsUUIDOnNonUpdateEvents) {
    DocumentSourceChangeStreamSpec spec;
    spec.setFullDocument(FullDocumentModeEnum::kUpdateLookup);
    spec.setMatchCollectionUUIDForUpdateLookup(true);

    auto insertEntry = makeOplogEntry(repl::OpTypeEnum::kInsert,
                                      nss,
                                      BSON("_id" << 1 << "x" << 2),  // o
                                      testUuid(),
                                      boost::none,        // fromMigrate
                                      BSON("_id" << 1));  // o2
    auto event = applyTransformationWithSpec(insertEntry, spec);
    ASSERT_TRUE(event[DocumentSourceChangeStream::kCollectionUuidField].missing());
}

TEST(ChangeStreamEventTransformTest, ShowExpandedEventsEmitsCollectionUUIDWithoutMatchFlag) {
    DocumentSourceChangeStreamSpec spec;
    spec.setShowExpandedEvents(true);

    auto event = applyTransformationWithSpec(makeUpdateOplogEntry(), spec);
    ASSERT_VALUE_EQ(event[DocumentSourceChangeStream::kCollectionUuidField], Value(testUuid()));
}

TEST(ChangeStreamEventTransformTest, UpdateLookupTargetUUIDEmitsCollectionUUID) {
    DocumentSourceChangeStreamSpec spec;
    spec.setFullDocument(FullDocumentModeEnum::kUpdateLookup);
    spec.setUpdateLookupTarget(UpdateLookupTargetEnum::kUUID);

    auto event = applyTransformationWithSpec(makeUpdateOplogEntry(), spec);
    ASSERT_VALUE_EQ(event[DocumentSourceChangeStream::kCollectionUuidField], Value(testUuid()));
}

TEST(ChangeStreamEventTransformTest, UpdateLookupTargetNamespaceAndUUIDEmitsCollectionUUID) {
    DocumentSourceChangeStreamSpec spec;
    spec.setFullDocument(FullDocumentModeEnum::kUpdateLookup);
    spec.setUpdateLookupTarget(UpdateLookupTargetEnum::kNamespaceAndUUID);

    auto event = applyTransformationWithSpec(makeUpdateOplogEntry(), spec);
    ASSERT_VALUE_EQ(event[DocumentSourceChangeStream::kCollectionUuidField], Value(testUuid()));
}

TEST(ChangeStreamEventTransformTest, UpdateLookupTargetNamespaceOmitsCollectionUUID) {
    DocumentSourceChangeStreamSpec spec;
    spec.setFullDocument(FullDocumentModeEnum::kUpdateLookup);
    spec.setUpdateLookupTarget(UpdateLookupTargetEnum::kNamespace);

    auto event = applyTransformationWithSpec(makeUpdateOplogEntry(), spec);
    ASSERT_TRUE(event[DocumentSourceChangeStream::kCollectionUuidField].missing());
}

TEST(ChangeStreamEventTransformTest, UpdateLookupTargetUUIDOmitsUUIDOnNonUpdateEvents) {
    DocumentSourceChangeStreamSpec spec;
    spec.setFullDocument(FullDocumentModeEnum::kUpdateLookup);
    spec.setUpdateLookupTarget(UpdateLookupTargetEnum::kUUID);

    auto insertEntry = makeOplogEntry(repl::OpTypeEnum::kInsert,
                                      nss,
                                      BSON("_id" << 1 << "x" << 2),  // o
                                      testUuid(),
                                      boost::none,        // fromMigrate
                                      BSON("_id" << 1));  // o2
    auto event = applyTransformationWithSpec(insertEntry, spec);
    ASSERT_TRUE(event[DocumentSourceChangeStream::kCollectionUuidField].missing());
}

// Exposes the protected makeResumeToken() so its version selection can be tested directly.
class ChangeStreamEventTransformationForTest final : public ChangeStreamEventTransformation {
public:
    ChangeStreamEventTransformationForTest(const boost::intrusive_ptr<ExpressionContext>& expCtx,
                                           const DocumentSourceChangeStreamSpec& spec)
        : ChangeStreamEventTransformation(expCtx, spec) {}

    using ChangeStreamEventTransformation::makeResumeToken;

    Document applyTransformation(const Document&) const override {
        return Document{};
    }

    std::set<std::string> getFieldNameDependencies() const override {
        return {};
    }
};

TEST(ChangeStreamEventTransformTest,
     MakeResumeTokenAdoptsStreamVersionOnlyAfterSurpassingResumeToken) {
    const Timestamp resumeClusterTime(100, 1);
    const size_t resumeTxnOpIndex = 5;
    const int resumeTokenVersion = 1;
    const int streamTokenVersion = 2;

    ResumeTokenData resumeData{resumeClusterTime,
                               resumeTokenVersion,
                               resumeTxnOpIndex,
                               boost::optional<UUID>{testUuid()},
                               Value(Document{{"_id", 1}}),
                               ResumeTokenData::kNotFromInvalidate,
                               ResumeTokenData::kEventToken};

    DocumentSourceChangeStreamSpec spec;
    spec.setResumeAfter(ResumeToken(resumeData));

    auto expCtx = make_intrusive<ExpressionContextForTest>(nss);
    expCtx->setChangeStreamTokenVersion(streamTokenVersion);
    ChangeStreamEventTransformationForTest transformer(expCtx, spec);

    auto tokenVersionFor = [&](Timestamp clusterTime, size_t txnOpIndex) {
        return transformer
            .makeResumeToken(Value(clusterTime),
                             Value(static_cast<long long>(txnOpIndex)),
                             Value(testUuid()),
                             DocumentSourceChangeStream::kInsertOpType,
                             Value(Document{{"_id", 1}}),
                             Value())
            .version;
    };

    // An event past the resume point adopts the stream's token version.
    ASSERT_EQ(streamTokenVersion, tokenVersionFor(Timestamp(101, 1), 0));
    ASSERT_EQ(streamTokenVersion, tokenVersionFor(resumeClusterTime, resumeTxnOpIndex + 1));

    // An event at the resume point keeps the resume token's version.
    ASSERT_EQ(resumeTokenVersion, tokenVersionFor(resumeClusterTime, resumeTxnOpIndex));

    // An event with an older clusterTime keeps the resume token's version even when its txnOpIndex
    // is higher, because txnOpIndex only orders events that share the resume token's clusterTime.
    ASSERT_EQ(resumeTokenVersion, tokenVersionFor(Timestamp(99, 1), resumeTxnOpIndex + 1));
}

TEST(ChangeStreamEventTransformTest, DefaultTransformationDoesNotDependOnTid) {
    DocumentSourceChangeStreamSpec spec;
    spec.setStartAtOperationTime(kDefaultTs);
    ChangeStreamDefaultEventTransformation transformer(make_intrusive<ExpressionContextForTest>(),
                                                       spec);
    const auto dependencies = transformer.getFieldNameDependencies();
    ASSERT_FALSE(dependencies.contains(std::string{repl::OplogEntry::kTidFieldName}));
}

}  // namespace
}  // namespace mongo
