// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/s/change_streams/control_events.h"

#include "mongo/db/namespace_spec_gen.h"
#include "mongo/unittest/unittest.h"

#include <string>

#include <boost/optional/optional.hpp>

namespace mongo {
namespace {

TEST(ControlEventTest,
     GivenInvalidEventAsDocument_WhenCallingParseControlEvent_ThenParsingThrowsAnException) {
    Document event = Document(BSON("operationType" << "update"));
    ASSERT_THROWS(parseControlEvent(event), DBException);
}

TEST(
    ControlEventTest,
    GivenValidMoveChunkControlEventAsDocument_WhenCallingParseControlEvent_ThenParsingIsSuccessful) {
    Timestamp ts;
    ShardId donorShard("fromShard");
    ShardId recipientShard("toShard");
    Document event = Document(
        BSON("operationType" << MoveChunkControlEvent::opType << "clusterTime" << ts
                             << "operationDescription"
                             << BSON("donor" << donorShard << "recipient" << recipientShard
                                             << "allCollectionChunksMigratedFromDonor" << true)));

    ControlEvent expectedControlEvent = MoveChunkControlEvent{ts, donorShard, recipientShard, true};
    ASSERT_EQ(parseControlEvent(event), expectedControlEvent);
}

TEST(
    ControlEventTest,
    GivenInvalidMoveChunkControlEventAsDocument_WhenCallingParseControlEvent_ThenParsingThrowsAnException) {
    Document event = Document(BSON("operationType" << MoveChunkControlEvent::opType));
    ASSERT_THROWS(parseControlEvent(event), DBException);
}

TEST(
    ControlEventTest,
    GivenValidMovePrimaryControlEventAsDocument_WhenCallingParseControlEvent_ThenParsingIsSuccessful) {
    Timestamp ts;
    ShardId donorShard("fromShard");
    ShardId recipientShard("toShard");
    Document event =
        Document(BSON("operationType" << MovePrimaryControlEvent::opType << "clusterTime" << ts
                                      << "operationDescription"
                                      << BSON("from" << donorShard << "to" << recipientShard)));

    ControlEvent expectedControlEvent = MovePrimaryControlEvent{ts, donorShard, recipientShard};
    ASSERT_EQ(parseControlEvent(event), expectedControlEvent);
}

TEST(
    ControlEventTest,
    GivenInvalidMovePrimaryControlEventAsDocument_WhenCallingParseControlEvent_ThenParsingThrowsAnException) {
    Document event = Document(BSON("operationType" << MovePrimaryControlEvent::opType));
    ASSERT_THROWS(parseControlEvent(event), DBException);
}

TEST(
    ControlEventTest,
    GivenValidNamespacePlacementChangedControlEventAsDocument_WhenCallingParseControlEvent_ThenParsingIsSuccessful) {
    Timestamp ts;

    auto nss = NamespaceString::kDefaultInitialSyncIdNamespace;
    auto nssSpec = [&]() {
        NamespaceSpec nssSpec;
        nssSpec.setDb(nss.dbName());
        nssSpec.setColl(nss.coll());
        return nssSpec;
    }();

    Document event =
        Document(BSON("operationType" << NamespacePlacementChangedControlEvent::opType
                                      << "clusterTime" << ts << "ns" << nssSpec.toBSON()));

    ControlEvent expectedControlEvent = NamespacePlacementChangedControlEvent{ts, nss};
    ASSERT_EQ(parseControlEvent(event), expectedControlEvent);
}

TEST(
    ControlEventTest,
    GivenValidNamespacePlacementChangedControlEventAsDocumentWithDbFieldOnly_WhenCallingParseControlEvent_ThenParsingIsSuccessful) {
    Timestamp ts;

    NamespaceString nss(NamespaceString::kDefaultInitialSyncIdNamespace.dbName());
    auto nssSpec = [&]() {
        NamespaceSpec nssSpec;
        nssSpec.setDb(nss.dbName());
        return nssSpec;
    }();

    Document event =
        Document(BSON("operationType" << NamespacePlacementChangedControlEvent::opType
                                      << "clusterTime" << ts << "ns" << nssSpec.toBSON()));

    ControlEvent expectedControlEvent = NamespacePlacementChangedControlEvent{ts, nss};
    ASSERT_EQ(parseControlEvent(event), expectedControlEvent);
}

TEST(
    ControlEventTest,
    GivenValidNamespacePlacementChangedControlEventAsDocumentForTheWholeCluster_WhenCallingParseControlEvent_ThenParsingIsSuccessful) {
    Timestamp ts;

    Document event =
        Document(BSON("operationType" << NamespacePlacementChangedControlEvent::opType
                                      << "clusterTime" << ts << "ns" << NamespaceSpec().toBSON()));

    ControlEvent expectedControlEvent =
        NamespacePlacementChangedControlEvent{ts, NamespaceString::kEmpty};
    ASSERT_EQ(parseControlEvent(event), expectedControlEvent);
}

TEST(
    ControlEventTest,
    GivenInvalidNamespacePlacementChangedControlEventAsDocumentWithOnlyCollectionBeingProvided_WhenCallingParseControlEvent_ThenParsingThrowsAnException) {
    Document event =
        Document(BSON("operationType" << NamespacePlacementChangedControlEvent::opType));
    ASSERT_THROWS(parseControlEvent(event), DBException);
}

TEST(
    ControlEventTest,
    GivenInvalidNamespacePlacementChangedControlEventAsDocument_WhenCallingParseControlEvent_ThenParsingThrowsAnException) {
    Document event =
        Document(BSON("operationType" << NamespacePlacementChangedControlEvent::opType));
    ASSERT_THROWS(parseControlEvent(event), DBException);
}

TEST(
    ControlEventTest,
    GivenValidDatabaseCreatedControlEventAsDocument_WhenCallingParseControlEvent_ThenParsingIsSuccessful) {
    Timestamp ts;
    DatabaseName dbName = DatabaseName::kConfig;
    Document event = Document(BSON("operationType" << DatabaseCreatedControlEvent::opType
                                                   << "clusterTime" << ts << "fullDocument"
                                                   << BSON("_id" << dbName.toString_forTest())));

    ControlEvent expectedControlEvent = DatabaseCreatedControlEvent{ts, dbName};
    ASSERT_EQ(parseControlEvent(event), expectedControlEvent);
}

TEST(
    ControlEventTest,
    GivenInvalidDatabaseCreatedControlEventAsDocument_WhenCallingParseControlEvent_ThenParsingThrowsAnException) {
    Document event = Document(BSON("operationType" << DatabaseCreatedControlEvent::opType));
    ASSERT_THROWS(parseControlEvent(event), DBException);
}

TEST(ControlEventTest, RequiredEventFieldsForControlEventMatchesParsing) {
    const Timestamp ts;
    const ShardId shard("shard");
    const auto dbNameString = DatabaseName::kConfig.toString_forTest();
    const auto nss = NamespaceString::kDefaultInitialSyncIdNamespace;
    NamespaceSpec nssSpec;
    nssSpec.setDb(nss.dbName());
    nssSpec.setColl(nss.coll());

    // A known-good event for each control event type, independent of the declared dependencies.
    auto makeValidEvent = [&](std::string_view opType) {
        if (opType == MoveChunkControlEvent::opType) {
            return Document(
                BSON("operationType"
                     << opType << "clusterTime" << ts << "operationDescription"
                     << BSON("donor" << shard << "recipient" << shard
                                     << "allCollectionChunksMigratedFromDonor" << true)));
        }
        if (opType == MovePrimaryControlEvent::opType) {
            return Document(BSON("operationType" << opType << "clusterTime" << ts
                                                 << "operationDescription"
                                                 << BSON("from" << shard << "to" << shard)));
        }
        if (opType == NamespacePlacementChangedControlEvent::opType) {
            return Document(
                BSON("operationType" << opType << "clusterTime" << ts << "ns" << nssSpec.toBSON()));
        }
        if (opType == DatabaseCreatedControlEvent::opType) {
            return Document(BSON("operationType" << opType << "clusterTime" << ts << "fullDocument"
                                                 << BSON("_id" << dbNameString)));
        }
        MONGO_UNREACHABLE_TASSERT(14224601);
    };

    for (auto opType : {MoveChunkControlEvent::opType,
                        MovePrimaryControlEvent::opType,
                        NamespacePlacementChangedControlEvent::opType,
                        DatabaseCreatedControlEvent::opType}) {
        auto requiredFields = requiredEventFieldsForControlEvent(opType);
        ASSERT_TRUE(requiredFields.has_value()) << opType;

        // Keep only the fields the stage declares as dependencies, then verify the parser still
        // succeeds. This catches new fields read by the parser but missing from the declarations.
        auto validEvent = makeValidEvent(opType);
        MutableDocument projectedEvent;
        for (const auto& field : *requiredFields) {
            projectedEvent[field] = validEvent[std::string_view{field}];
        }
        projectedEvent.copyMetaDataFrom(validEvent);
        ASSERT_DOES_NOT_THROW(parseControlEvent(projectedEvent.freeze()))
            << "declared fields for " << opType << " are not sufficient for parsing";
    }

    ASSERT_FALSE(requiredEventFieldsForControlEvent("notAControlEvent").has_value());
}

TEST(ControlEventTest, RequiredEventFieldsForControlEventsUnionsAllOperationTypes) {
    auto fields = requiredEventFieldsForControlEvents(
        {std::string{MovePrimaryControlEvent::opType},
         std::string{NamespacePlacementChangedControlEvent::opType}});
    ASSERT_EQ(4u, fields.size());
    ASSERT_TRUE(fields.contains("operationType"));
    ASSERT_TRUE(fields.contains("clusterTime"));
    ASSERT_TRUE(fields.contains("operationDescription"));
    ASSERT_TRUE(fields.contains("ns"));
    ASSERT_FALSE(fields.contains("fullDocument"));
}

}  // namespace
}  // namespace mongo
