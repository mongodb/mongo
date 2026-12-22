// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/pipeline/document_source_change_stream.h"

#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/json.h"
#include "mongo/db/auth/action_set.h"
#include "mongo/db/auth/action_type.h"
#include "mongo/db/auth/authorization_session.h"
#include "mongo/db/auth/authorization_session_for_test.h"
#include "mongo/db/auth/authz_session_external_state_mock.h"
#include "mongo/db/auth/privilege.h"
#include "mongo/db/auth/resource_pattern.h"
#include "mongo/db/change_stream_metrics_util.h"
#include "mongo/db/commands/server_status/server_status_metric.h"
#include "mongo/db/database_name.h"
#include "mongo/db/exec/agg/change_stream_transform_stage.h"
#include "mongo/db/exec/agg/document_source_to_stage_registry.h"
#include "mongo/db/exec/agg/mock_stage.h"
#include "mongo/db/exec/document_value/document.h"
#include "mongo/db/exec/document_value/document_value_test_util.h"
#include "mongo/db/exec/document_value/value.h"
#include "mongo/db/exec/matcher/matcher.h"
#include "mongo/db/index/index_constants.h"
#include "mongo/db/pipeline/change_stream_filter_helpers.h"
#include "mongo/db/pipeline/change_stream_helpers.h"
#include "mongo/db/pipeline/change_stream_read_mode.h"
#include "mongo/db/pipeline/change_stream_reader_builder.h"
#include "mongo/db/pipeline/change_stream_reader_builder_mock.h"
#include "mongo/db/pipeline/change_stream_stage_test_fixture.h"
#include "mongo/db/pipeline/data_to_shards_allocation_query_service_mock.h"
#include "mongo/db/pipeline/document_source.h"
#include "mongo/db/pipeline/document_source_change_stream_add_post_image.h"
#include "mongo/db/pipeline/document_source_change_stream_add_pre_image.h"
#include "mongo/db/pipeline/document_source_change_stream_check_invalidate.h"
#include "mongo/db/pipeline/document_source_change_stream_check_resumability.h"
#include "mongo/db/pipeline/document_source_change_stream_convert_errors.h"
#include "mongo/db/pipeline/document_source_change_stream_end_of_transaction.h"
#include "mongo/db/pipeline/document_source_change_stream_ensure_resume_token_present.h"
#include "mongo/db/pipeline/document_source_change_stream_handle_topology_change.h"
#include "mongo/db/pipeline/document_source_change_stream_handle_topology_change_v2.h"
#include "mongo/db/pipeline/document_source_change_stream_inject_control_events.h"
#include "mongo/db/pipeline/document_source_change_stream_oplog_match.h"
#include "mongo/db/pipeline/document_source_change_stream_split_large_event.h"
#include "mongo/db/pipeline/document_source_change_stream_transform.h"
#include "mongo/db/pipeline/document_source_change_stream_unwind_transaction.h"
#include "mongo/db/pipeline/document_source_match.h"
#include "mongo/db/pipeline/document_source_project.h"
#include "mongo/db/pipeline/end_of_transaction_rebuild_state.h"
#include "mongo/db/pipeline/pipeline.h"
#include "mongo/db/pipeline/resume_token.h"
#include "mongo/db/query/collation/collator_interface_mock.h"
#include "mongo/db/query/compiler/dependency_analysis/dependencies.h"
#include "mongo/db/query/query_shape/serialization_options.h"
#include "mongo/db/repl/oplog_entry.h"
#include "mongo/db/repl/oplog_entry_gen.h"
#include "mongo/db/repl/oplog_entry_test_helpers.h"
#include "mongo/db/repl/optime.h"
#include "mongo/db/repl/replication_coordinator.h"
#include "mongo/db/s/resharding/resharding_change_event_o2_field_gen.h"
#include "mongo/db/s/resharding/resharding_util.h"
#include "mongo/db/session/logical_session_id.h"
#include "mongo/db/session/logical_session_id_gen.h"
#include "mongo/db/shard_role/lock_manager/d_concurrency.h"
#include "mongo/db/shard_role/shard_catalog/collection.h"
#include "mongo/db/shard_role/shard_catalog/collection_catalog.h"
#include "mongo/db/shard_role/shard_catalog/collection_mock.h"
#include "mongo/db/tenant_id.h"
#include "mongo/otel/metrics/metric_names.h"
#include "mongo/otel/metrics/metrics_test_util.h"
#include "mongo/stdx/unordered_set.h"
#include "mongo/transport/mock_session.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/pcre.h"
#include "mongo/util/str.h"
#include "mongo/util/uuid.h"

#include <array>
#include <deque>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <set>
#include <string_view>
#include <vector>

#include <boost/none.hpp>
#include <boost/optional/optional.hpp>
#include <boost/smart_ptr/intrusive_ptr.hpp>
#include <fmt/format.h>

namespace mongo {
namespace {
using namespace std::literals::string_view_literals;
using namespace change_stream_test_helper;

using boost::intrusive_ptr;
using repl::OplogEntry;
using repl::OpTypeEnum;

using D = Document;
using V = Value;

using DSChangeStream = DocumentSourceChangeStream;
using exec::agg::GetNextResult;

// Deterministic values used for testing
const UUID testConstUuid = UUID::parse("6948DF80-14BD-4E04-8842-7668D9C001F5").getValue();

// Extract a stage from the pipeline by type. Returns nullptr if the pipeline does not contain a
// stage of that type.
template <typename Stage>
const Stage* getStageFromPipeline(const Pipeline* pipeline) {
    for (const auto& stage : pipeline->getSources()) {
        if (stage->getId() == Stage::id) {
            return dynamic_cast<const Stage*>(stage.get());
        }
    }
    return nullptr;
}

void assertCommitTimestamp(bool showCommitTimestamp, const Document& doc) {
    if (showCommitTimestamp) {
        ASSERT_EQ(kDefaultCommitTs, doc[DSChangeStream::kCommitTimestampField].getTimestamp());
    } else {
        ASSERT_TRUE(doc[DSChangeStream::kCommitTimestampField].missing());
    }
}

// The field carrying the commit-time accounting metadata of a coordinated (multi-shard)
// transaction.
constexpr std::string_view kEndOfTransactionScopesField = "endOfTransactionScopes"sv;

// Builds a prepared applyOps oplog entry holding a single insert into 'writtenNss'.
repl::OplogEntry makePreparedApplyOpsEntry(const NamespaceString& writtenNss, repl::OpTime opTime) {
    Document preparedApplyOps{
        {"applyOps",
         Value{std::vector<Document>{
             Document{{"op", "i"sv},
                      {"ns", writtenNss.ns_forTest()},
                      {"ui", testUuid()},
                      {"o", Value{Document{{"_id", 123}, {"x", "hallo"sv}}}}}}}},
        {"prepare", true},
    };
    return makeOplogEntry(OpTypeEnum::kCommand,
                          nss.getCommandNS(),
                          preparedApplyOps.toBson(),
                          testUuid(),
                          boost::none,
                          boost::none,
                          opTime);
}

// Builds the commit oplog entry of a coordinated (multi-shard) transaction. The commit entry
// carries the commit-time accounting metadata ('endOfTransactionScopes') and links back to the
// prepared applyOps entry that holds the transaction's operations.
repl::OplogEntry makeCoordinatedCommitEntry(const BSONObj& endOfTransactionScopes,
                                            repl::OpTime prevWriteOpTime) {
    OperationSessionInfo sessionInfo;
    sessionInfo.setTxnNumber(1);
    sessionInfo.setSessionId(makeLogicalSessionIdForTest());
    repl::DurableOplogEntry commitEntry(
        kDefaultOpTime,                   // optime
        OpTypeEnum::kCommand,             // opType
        nss.getCommandNS(),               // namespace
        boost::none,                      // uuid
        boost::none,                      // fromMigrate
        boost::none,                      // checkExistenceForDiffInsert
        boost::none,                      // versionContext
        repl::OplogEntry::kOplogVersion,  // version
        BSON("commitTransaction" << 1 << "commitTimestamp" << kDefaultCommitTs
                                 << "endOfTransactionScopes" << endOfTransactionScopes),  // o
        boost::none,                                                                      // o2
        sessionInfo,      // sessionInfo
        boost::none,      // upsert
        Date_t(),         // wall clock time
        {},               // statement ids
        prevWriteOpTime,  // optime of previous write within same transaction
        boost::none,      // pre-image optime
        boost::none,      // post-image optime
        boost::none,      // ShardId of resharding recipient
        boost::none,      // _id
        boost::none);     // needsRetryImage
    return repl::OplogEntry(std::move(commitEntry));
}

// Builds the commit oplog entry of a prepared replica-set / single-shard transaction. The commit
// entry carries the 'allowEndOfTransaction' marker on 'o2' but no 'endOfTransactionScopes'
// metadata, so the transaction is not coordinated. It links back to the prepared applyOps entry
// that holds the transaction's operations.
repl::OplogEntry makePreparedReplicaSetCommitEntry(repl::OpTime prevWriteOpTime) {
    OperationSessionInfo sessionInfo;
    sessionInfo.setTxnNumber(1);
    sessionInfo.setSessionId(makeLogicalSessionIdForTest());
    repl::DurableOplogEntry commitEntry(
        kDefaultOpTime,                   // optime
        OpTypeEnum::kCommand,             // opType
        nss.getCommandNS(),               // namespace
        boost::none,                      // uuid
        boost::none,                      // fromMigrate
        boost::none,                      // checkExistenceForDiffInsert
        boost::none,                      // versionContext
        repl::OplogEntry::kOplogVersion,  // version
        BSON("commitTransaction" << 1 << "commitTimestamp" << kDefaultCommitTs),  // o
        BSON("allowEndOfTransaction" << true),                                    // o2
        sessionInfo,                                                              // sessionInfo
        boost::none,                                                              // upsert
        Date_t(),                                                                 // wall clock time
        {},                                                                       // statement ids
        prevWriteOpTime,  // optime of previous write within same transaction
        boost::none,      // pre-image optime
        boost::none,      // post-image optime
        boost::none,      // ShardId of resharding recipient
        boost::none,      // _id
        boost::none);     // needsRetryImage
    return repl::OplogEntry(std::move(commitEntry));
}

// Runs 'commitEntry' (whose transaction's prepared entries are 'transactionEntries') through the
// shard part of the change stream pipeline and returns every result produced by the transform stage
// (the stage after the unwind stage), including change stream control documents. The transform
// stage passes control documents through unchanged and converts the unwound raw operations into
// change events.
std::vector<GetNextResult> runShardPipeline(ChangeStreamStageTest* test,
                                            const repl::OplogEntry& commitEntry,
                                            const std::vector<repl::OplogEntry>& transactionEntries,
                                            const BSONObj& spec) {
    auto execPipeline = test->makeExecPipeline(commitEntry, spec);
    test->getExpCtx()->setMongoProcessInterface(
        std::make_unique<ChangeStreamMockMongoInterface>(transactionEntries));

    auto* transform = execPipeline->getStages()[3].get();
    tassert(13875103,
            "expected the shard pipeline's stage after the unwind stage to be the transform stage",
            dynamic_cast<exec::agg::ChangeStreamTransformStage*>(transform) != nullptr);
    std::vector<GetNextResult> results;
    for (auto next = transform->getNext(); next.isAdvanced() || next.isAdvancedControlDocument();
         next = transform->getNext()) {
        results.push_back(std::move(next));
    }
    return results;
}

TEST(EffectiveUpdateLookupTargetTest, DefaultsDeprecatedFlagAndExplicitPrecedence) {
    DocumentSourceChangeStreamSpec spec;
    ASSERT(change_stream::effectiveUpdateLookupTarget(spec) == UpdateLookupTargetEnum::kNamespace);

    spec.setMatchCollectionUUIDForUpdateLookup(true);
    ASSERT(change_stream::effectiveUpdateLookupTarget(spec) ==
           UpdateLookupTargetEnum::kNamespaceAndUUID);

    spec.setUpdateLookupTarget(UpdateLookupTargetEnum::kNamespace);
    ASSERT(change_stream::effectiveUpdateLookupTarget(spec) == UpdateLookupTargetEnum::kNamespace);
    spec.setUpdateLookupTarget(UpdateLookupTargetEnum::kNamespaceAndUUID);
    ASSERT(change_stream::effectiveUpdateLookupTarget(spec) ==
           UpdateLookupTargetEnum::kNamespaceAndUUID);
    spec.setUpdateLookupTarget(UpdateLookupTargetEnum::kUUID);
    ASSERT(change_stream::effectiveUpdateLookupTarget(spec) == UpdateLookupTargetEnum::kUUID);
}

TEST_F(ChangeStreamStageTest, ShouldRejectNonObjectArg) {
    auto expCtx = getExpCtx();

    ASSERT_THROWS_CODE(DSChangeStream::createFromBson(
                           BSON(DSChangeStream::kStageName << "invalid").firstElement(), expCtx),
                       AssertionException,
                       50808);

    ASSERT_THROWS_CODE(DSChangeStream::createFromBson(
                           BSON(DSChangeStream::kStageName << 12345).firstElement(), expCtx),
                       AssertionException,
                       50808);
}

TEST_F(ChangeStreamStageTest, ShouldRejectUnrecognizedOption) {
    auto expCtx = getExpCtx();

    ASSERT_THROWS_CODE(
        DSChangeStream::createFromBson(
            BSON(DSChangeStream::kStageName << BSON("unexpected" << 4)).firstElement(), expCtx),
        AssertionException,
        40415);

    // In older versions this option was accepted.
    ASSERT_THROWS_CODE(DSChangeStream::createFromBson(
                           BSON(DSChangeStream::kStageName << BSON(
                                    "$_resumeAfterClusterTime" << BSON("ts" << Timestamp(0, 1))))
                               .firstElement(),
                           expCtx),
                       AssertionException,
                       40415);
}

TEST_F(ChangeStreamStageTest, ShouldRejectNonStringFullDocumentOption) {
    auto expCtx = getExpCtx();

    ASSERT_THROWS_CODE(
        DSChangeStream::createFromBson(
            BSON(DSChangeStream::kStageName << BSON("fullDocument" << true)).firstElement(),
            expCtx),
        AssertionException,
        ErrorCodes::TypeMismatch);
}

TEST_F(ChangeStreamStageTest, ShouldRejectUnrecognizedFullDocumentOption) {
    auto expCtx = getExpCtx();

    ASSERT_THROWS_CODE(DSChangeStream::createFromBson(BSON(DSChangeStream::kStageName << BSON(
                                                               "fullDocument" << "unrecognized"))
                                                          .firstElement(),
                                                      expCtx),
                       AssertionException,
                       ErrorCodes::BadValue);
}

// Resource patterns $changeStream requires on 'nss'. 'boost::none' omits 'showSystemEvents'.
std::set<std::string> changeStreamRequiredResources(const NamespaceString& nss,
                                                    boost::optional<bool> showSystemEvents) {
    BSONObjBuilder specBuilder;
    if (showSystemEvents) {
        specBuilder.append("showSystemEvents", *showSystemEvents);
    }
    auto spec = BSON(DSChangeStream::kStageName << specBuilder.obj());
    auto liteParsed =
        DSChangeStream::LiteParsed::parse(nss, spec.firstElement(), LiteParserOptions{});

    std::set<std::string> resources;
    for (const auto& privilege :
         liteParsed->requiredPrivileges(false /*isMongos*/, false /*bypass*/)) {
        // Every privilege must require both actions, or it could be satisfied without read access.
        ASSERT_TRUE(privilege.includesAction(ActionType::find)) << privilege.getResourcePattern();
        ASSERT_TRUE(privilege.includesAction(ActionType::changeStream))
            << privilege.getResourcePattern();
        resources.insert(privilege.getResourcePattern().toString());
    }
    return resources;
}

TEST_F(ChangeStreamStageTest, ShowSystemEventsDoesNotChangeRequiredPrivileges) {
    // 'showSystemEvents' must not require privileges beyond those of the stream's scope. Events on
    // system.js are filtered out instead when the user cannot read system.js.
    const auto collNss = NamespaceString::createNamespaceString_forTest("testdb", "userColl");
    const auto dbNss = NamespaceString::makeCollectionlessAggregateNSS(
        DatabaseName::createDatabaseName_forTest(boost::none, "testdb"));
    const auto clusterNss = NamespaceString::makeCollectionlessAggregateNSS(DatabaseName::kAdmin);

    for (const auto& showSystemEvents :
         {boost::optional<bool>{}, boost::optional<bool>{false}, boost::optional<bool>{true}}) {
        ASSERT_EQ(changeStreamRequiredResources(collNss, showSystemEvents),
                  std::set<std::string>{"<testdb.userColl>"});
        ASSERT_EQ(changeStreamRequiredResources(dbNss, showSystemEvents),
                  std::set<std::string>{"<database testdb>"});
        ASSERT_EQ(changeStreamRequiredResources(clusterNss, showSystemEvents),
                  std::set<std::string>{"<all normal resources>"});
    }
}

const ActionSet kChangeStreamReadActions{ActionType::changeStream, ActionType::find};

// Replaces the authorization session of 'client' with an enforcing one holding 'privileges'.
void setClientPrivileges(Client* client, PrivilegeVector privileges) {
    // A session must be logged out before it is destroyed.
    if (AuthorizationSession::exists(client)) {
        AuthorizationSession::get(client)->logoutAllDatabases("Replaced by test");
    }
    auto session = std::make_unique<AuthorizationSessionForTest>(
        std::make_unique<AuthzSessionExternalStateMock>(client), client);
    session->assumePrivilegesForDB(std::move(privileges), DatabaseName::kAdmin);
    AuthorizationSession::set(client, std::move(session));
}

/**
 * Tests the namespace regex of 'showSystemEvents' streams: system.js is only matched when the user
 * can read it, while the other system namespaces exposed by the flag are always matched.
 */
class ChangeStreamShowSystemEventsAuthTest : public ChangeStreamStageTest {
protected:
    const DatabaseName testDb = DatabaseName::createDatabaseName_forTest(boost::none, "testdb");
    const NamespaceString dbStreamNss = NamespaceString::makeCollectionlessAggregateNSS(testDb);
    const NamespaceString clusterStreamNss =
        NamespaceString::makeCollectionlessAggregateNSS(DatabaseName::kAdmin);

    // Returns whether a 'showSystemEvents' stream on 'streamNss' matches events on 'eventNs'.
    bool streamMatches(const NamespaceString& streamNss, std::string_view eventNs) {
        auto expCtx = getExpCtx();
        expCtx->setNamespaceString(streamNss);
        DocumentSourceChangeStreamSpec spec;
        spec.setShowSystemEvents(true);
        expCtx->setChangeStreamSpec(spec);
        return static_cast<bool>(
            pcre::Regex(DSChangeStream::getNsRegexForChangeStream(expCtx)).matchView(eventNs));
    }

    // Grants 'scopePrivilege' plus 'extra', then returns whether system.js is matched. Also checks
    // that the other system namespaces exposed by 'showSystemEvents' are always matched.
    bool systemJsVisible(const NamespaceString& streamNss,
                         const Privilege& scopePrivilege,
                         PrivilegeVector extra = {}) {
        extra.push_back(scopePrivilege);
        setClientPrivileges(getExpCtx()->getOperationContext()->getClient(), std::move(extra));
        for (auto ns : {"testdb.userColl",
                        "testdb.system.buckets.coll",
                        "testdb.system.resharding.coll",
                        "testdb.system.views"}) {
            ASSERT_TRUE(streamMatches(streamNss, ns)) << ns;
        }
        return streamMatches(streamNss, "testdb.system.js");
    }

    Privilege systemJsPrivilege(std::string_view ns, ActionSet actions = kChangeStreamReadActions) {
        return Privilege(
            ResourcePattern::forExactNamespace(NamespaceString::createNamespaceString_forTest(ns)),
            actions);
    }
};

TEST_F(ChangeStreamShowSystemEventsAuthTest, SystemJsVisibleWhenAuthorizationIsNotEnforced) {
    ASSERT_TRUE(streamMatches(dbStreamNss, "testdb.system.js"));
    ASSERT_TRUE(streamMatches(clusterStreamNss, "testdb.system.js"));
}

TEST_F(ChangeStreamShowSystemEventsAuthTest, DbStream) {
    const Privilege dbPrivilege(ResourcePattern::forDatabaseName(testDb), kChangeStreamReadActions);

    ASSERT_FALSE(systemJsVisible(dbStreamNss, dbPrivilege));
    // Both actions are required on system.js, as for the stream itself.
    ASSERT_FALSE(
        systemJsVisible(dbStreamNss,
                        dbPrivilege,
                        {systemJsPrivilege("testdb.system.js", ActionSet{ActionType::find})}));
    // A grant on another database's system.js does not count.
    ASSERT_FALSE(
        systemJsVisible(dbStreamNss, dbPrivilege, {systemJsPrivilege("otherdb.system.js")}));
    ASSERT_TRUE(systemJsVisible(dbStreamNss, dbPrivilege, {systemJsPrivilege("testdb.system.js")}));
}

TEST_F(ChangeStreamShowSystemEventsAuthTest, ClusterStream) {
    const Privilege anyNormalPrivilege(ResourcePattern::forAnyNormalResource(boost::none),
                                       kChangeStreamReadActions);

    ASSERT_FALSE(systemJsVisible(clusterStreamNss, anyNormalPrivilege));
    // A grant on a single database's system.js does not cover every database.
    ASSERT_FALSE(systemJsVisible(
        clusterStreamNss, anyNormalPrivilege, {systemJsPrivilege("testdb.system.js")}));
    ASSERT_TRUE(systemJsVisible(
        clusterStreamNss,
        anyNormalPrivilege,
        {Privilege(ResourcePattern::forCollectionName(
                       boost::none, NamespaceString::kSystemDotJavascriptCollectionName),
                   kChangeStreamReadActions)}));
}

TEST_F(ChangeStreamStageTest, ShouldRejectMatchCollectionUUIDForUpdateLookupWithoutUpdateLookup) {
    auto expCtx = getExpCtx();

    // Omitting 'fullDocument' defaults to 'default', not 'updateLookup'.
    ASSERT_THROWS_CODE(
        DSChangeStream::createFromBson(
            BSON(DSChangeStream::kStageName << BSON("matchCollectionUUIDForUpdateLookup" << true))
                .firstElement(),
            expCtx),
        AssertionException,
        12888201);

    // 'matchCollectionUUIDForUpdateLookup' is only allowed for 'updateLookup'.
    ASSERT_DOES_NOT_THROW(
        DSChangeStream::createFromBson(
            BSON(DSChangeStream::kStageName << BSON("matchCollectionUUIDForUpdateLookup"
                                                    << true << "fullDocument" << "updateLookup"))
                .firstElement(),
            expCtx););

    ASSERT_THROWS_CODE(
        DSChangeStream::createFromBson(
            BSON(DSChangeStream::kStageName << BSON("matchCollectionUUIDForUpdateLookup"
                                                    << true << "fullDocument" << "required"))
                .firstElement(),
            expCtx),
        AssertionException,
        12888201);
}

TEST_F(ChangeStreamStageTest, ShouldRejectUpdateLookupTargetWithoutUpdateLookup) {
    auto expCtx = getExpCtx();

    // Omitting 'fullDocument' defaults to 'default', not 'updateLookup'.
    ASSERT_THROWS_CODE(
        DSChangeStream::createFromBson(
            BSON(DSChangeStream::kStageName << BSON("updateLookupTarget" << "uuid")).firstElement(),
            expCtx),
        AssertionException,
        13996800);

    // 'updateLookupTarget: "namespace"' is explicitly allowed (it is the default behavior).
    ASSERT_DOES_NOT_THROW(DSChangeStream::createFromBson(
                              BSON(DSChangeStream::kStageName << BSON(
                                       "updateLookupTarget" << "namespace"
                                                            << "fullDocument" << "updateLookup"))
                                  .firstElement(),
                              expCtx););

    // 'updateLookupTarget' is only allowed for 'updateLookup'.
    ASSERT_DOES_NOT_THROW(
        DSChangeStream::createFromBson(
            BSON(DSChangeStream::kStageName << BSON("updateLookupTarget" << "uuid" << "fullDocument"
                                                                         << "updateLookup"))
                .firstElement(),
            expCtx););

    ASSERT_THROWS_CODE(
        DSChangeStream::createFromBson(
            BSON(DSChangeStream::kStageName << BSON("updateLookupTarget" << "uuid" << "fullDocument"
                                                                         << "required"))
                .firstElement(),
            expCtx),
        AssertionException,
        13996800);

    ASSERT_THROWS_CODE(
        DSChangeStream::createFromBson(
            BSON(DSChangeStream::kStageName << BSON("updateLookupTarget" << "uuid" << "fullDocument"
                                                                         << "whenAvailable"))
                .firstElement(),
            expCtx),
        AssertionException,
        13996800);

    // 'updateLookupTarget' and the deprecated 'matchCollectionUUIDForUpdateLookup' are mutually
    // exclusive.
    ASSERT_THROWS_CODE(
        DSChangeStream::createFromBson(
            BSON(DSChangeStream::kStageName
                 << BSON("updateLookupTarget" << "uuid"
                                              << "matchCollectionUUIDForUpdateLookup" << true
                                              << "fullDocument" << "updateLookup"))
                .firstElement(),
            expCtx),
        AssertionException,
        13996802);
}

TEST_F(ChangeStreamStageTest, ShouldRejectUUIDUpdateLookupTargetThroughRouter) {
    auto expCtx = getExpCtx();
    auto* client = expCtx->getOperationContext()->getClient();
    setClientPrivileges(client,
                        {Privilege(ResourcePattern::forClusterResource(boost::none),
                                   ActionType::issueDirectShardOperations)});
    const auto spec =
        BSON(DSChangeStream::kStageName << BSON("updateLookupTarget" << "uuid"
                                                                     << "fullDocument"
                                                                     << "updateLookup"));

    expCtx->setInRouter(true);
    ASSERT_THROWS_CODE(
        DSChangeStream::createFromBson(spec.firstElement(), expCtx), AssertionException, 13996809);

    expCtx->setInRouter(false);
    expCtx->setFromRouter(true);
    ASSERT_THROWS_CODE(
        DSChangeStream::createFromBson(spec.firstElement(), expCtx), AssertionException, 13996809);
}

TEST_F(ChangeStreamStageTest, ShouldRejectBothStartAtOperationTimeAndResumeAfterOptions) {
    auto expCtx = getExpCtx();

    // Need to put the collection in the collection catalog so the resume token is valid.
    {
        Lock::GlobalWrite lk(expCtx->getOperationContext());
        std::shared_ptr<Collection> collection = std::make_shared<CollectionMock>(nss);
        CollectionCatalog::write(expCtx->getOperationContext(), [&](CollectionCatalog& catalog) {
            catalog.registerCollection(
                expCtx->getOperationContext(), std::move(collection), /*commitTime=*/boost::none);
        });
    }

    ASSERT_THROWS_CODE(DSChangeStream::createFromBson(
                           BSON(DSChangeStream::kStageName << BSON(
                                    "resumeAfter" << makeResumeToken(kDefaultTs,
                                                                     testUuid(),
                                                                     BSON("x" << 2 << "_id" << 1),
                                                                     DSChangeStream::kInsertOpType)
                                                  << "startAtOperationTime" << kDefaultTs))
                               .firstElement(),
                           expCtx),
                       AssertionException,
                       40674);
}

TEST_F(ChangeStreamStageTest, ShouldRejectBothStartAfterAndResumeAfterOptions) {
    auto expCtx = getExpCtx();
    auto opCtx = expCtx->getOperationContext();

    // Need to put the collection in the collection catalog so the resume token is validcollection
    {
        Lock::GlobalWrite lk(opCtx);
        std::shared_ptr<Collection> collection = std::make_shared<CollectionMock>(nss);
        CollectionCatalog::write(opCtx, [&](CollectionCatalog& catalog) {
            catalog.registerCollection(opCtx, std::move(collection), /*commitTime=*/boost::none);
        });
    }

    ASSERT_THROWS_CODE(
        DSChangeStream::createFromBson(
            BSON(DSChangeStream::kStageName
                 << BSON("resumeAfter" << makeResumeToken(kDefaultTs,
                                                          testUuid(),
                                                          BSON("x" << 2 << "_id" << 1),
                                                          DSChangeStream::kInsertOpType)
                                       << "startAfter"
                                       << makeResumeToken(kDefaultTs,
                                                          testUuid(),
                                                          BSON("x" << 2 << "_id" << 1),
                                                          DSChangeStream::kInsertOpType)))
                .firstElement(),
            expCtx),
        AssertionException,
        50865);
}

TEST_F(ChangeStreamStageTest, ShouldRejectBothStartAtOperationTimeAndStartAfterOptions) {
    auto expCtx = getExpCtx();
    auto opCtx = expCtx->getOperationContext();

    // Need to put the collection in the collection catalog so the resume token is valid.
    {
        Lock::GlobalWrite lk(opCtx);
        std::shared_ptr<Collection> collection = std::make_shared<CollectionMock>(nss);
        CollectionCatalog::write(opCtx, [&](CollectionCatalog& catalog) {
            catalog.registerCollection(opCtx, std::move(collection), /*commitTime=*/boost::none);
        });
    }

    ASSERT_THROWS_CODE(DSChangeStream::createFromBson(
                           BSON(DSChangeStream::kStageName << BSON(
                                    "startAfter" << makeResumeToken(kDefaultTs,
                                                                    testUuid(),
                                                                    BSON("x" << 2 << "_id" << 1),
                                                                    DSChangeStream::kInsertOpType)
                                                 << "startAtOperationTime" << kDefaultTs))
                               .firstElement(),
                           expCtx),
                       AssertionException,
                       40674);
}

TEST_F(ChangeStreamStageTest, ShouldRejectResumeAfterWithResumeTokenMissingUUID) {
    auto expCtx = getExpCtx();
    auto opCtx = expCtx->getOperationContext();

    // Need to put the collection in the collection catalog so the resume token is valid.
    {
        Lock::GlobalWrite lk(opCtx);
        std::shared_ptr<Collection> collection = std::make_shared<CollectionMock>(nss);
        CollectionCatalog::write(opCtx, [&](CollectionCatalog& catalog) {
            catalog.registerCollection(opCtx, std::move(collection), /*commitTime=*/boost::none);
        });
    }

    ASSERT_THROWS_CODE(
        DSChangeStream::createFromBson(
            BSON(DSChangeStream::kStageName
                 << BSON("resumeAfter" << makeResumeToken(
                             kDefaultTs, Value(), Value(), DSChangeStream::kInsertOpType)))
                .firstElement(),
            expCtx),
        AssertionException,
        ErrorCodes::InvalidResumeToken);
}

TEST_F(ChangeStreamStageTest, ShouldRejectResumeFromNamespacePlacementChangedEvent) {
    auto expCtx = getExpCtx();
    auto opCtx = expCtx->getOperationContext();

    // Need to put the collection in the collection catalog so the resume token is valid.
    {
        Lock::GlobalWrite lk(opCtx);
        std::shared_ptr<Collection> collection = std::make_shared<CollectionMock>(nss);
        CollectionCatalog::write(opCtx, [&](CollectionCatalog& catalog) {
            catalog.registerCollection(opCtx, std::move(collection), /*commitTime=*/boost::none);
        });
    }

    // An event resume token from a 'namespacePlacementChanged' control event is not a valid point
    // to resume a change stream from.
    ASSERT_THROWS_CODE(DSChangeStream::createFromBson(
                           BSON(DSChangeStream::kStageName
                                << BSON("resumeAfter" << makeResumeToken(
                                            kDefaultTs,
                                            testUuid(),
                                            Value(),
                                            DSChangeStream::kNamespacePlacementChangedOpType)))
                               .firstElement(),
                           expCtx),
                       AssertionException,
                       ErrorCodes::InvalidResumeToken);
}

TEST_F(ChangeStreamStageTestNoSetup, FailsWithNoReplicationCoordinator) {
    const auto spec = fromjson("{$changeStream: {}}");

    ASSERT_THROWS_CODE(DocumentSourceChangeStream::createFromBson(spec.firstElement(), getExpCtx()),
                       AssertionException,
                       40573);
}

TEST_F(ChangeStreamStageTest, CannotCreateStageForSystemCollection) {
    auto expressionContext = getExpCtx();
    expressionContext->setNamespaceString(
        NamespaceString::createNamespaceString_forTest("db", "system.namespace"));
    const auto spec = fromjson("{$changeStream: {allowToRunOnSystemNS: false}}");
    ASSERT_THROWS_CODE(DocumentSourceChangeStream::createFromBson(spec.firstElement(), getExpCtx()),
                       AssertionException,
                       ErrorCodes::InvalidNamespace);
}

TEST_F(ChangeStreamStageTest, CanCreateStageForSystemCollectionWhenAllowToRunOnSystemNSIsTrue) {
    auto expressionContext = getExpCtx();
    expressionContext->setNamespaceString(
        NamespaceString::createNamespaceString_forTest("db", "system.namespace"));
    expressionContext->setInRouter(false);
    const auto spec = fromjson("{$changeStream: {allowToRunOnSystemNS: true}}");
    DocumentSourceChangeStream::createFromBson(spec.firstElement(), getExpCtx());
}

TEST_F(ChangeStreamStageTest,
       CannotCreateStageForSystemCollectionWhenAllowToRunOnSystemNSIsTrueAndInMongos) {
    auto expressionContext = getExpCtx();
    expressionContext->setNamespaceString(
        NamespaceString::createNamespaceString_forTest("db", "system.namespace"));
    expressionContext->setInRouter(true);
    const auto spec = fromjson("{$changeStream: {allowToRunOnSystemNS: true}}");
    ASSERT_THROWS_CODE(DocumentSourceChangeStream::createFromBson(spec.firstElement(), getExpCtx()),
                       AssertionException,
                       ErrorCodes::InvalidNamespace);
}

TEST_F(ChangeStreamStageTest, CanCreateStageForNonSystemCollection) {
    const auto spec = fromjson("{$changeStream: {}}");
    DocumentSourceChangeStream::createFromBson(spec.firstElement(), getExpCtx());
}

TEST_F(ChangeStreamStageTest, ShowMigrationsSucceedsOnMongos) {
    auto expCtx = getExpCtx();
    expCtx->setInRouter(true);
    auto spec = fromjson("{$changeStream: {showMigrationEvents: true}}");

    ASSERT_DOES_NOT_THROW(DSChangeStream::createFromBson(spec.firstElement(), expCtx));
}

TEST_F(ChangeStreamStageTest, ChangeStreamBuiltInRegexesSingleCollection) {
    auto expCtx = getExpCtx();

    auto nss = NamespaceString::createNamespaceString_forTest("unittest"sv, "someCollection"sv);
    expCtx->setNamespaceString(nss);

    ASSERT_EQ("^unittest\\.someCollection$",
              DocumentSourceChangeStream::getNsRegexForChangeStream(expCtx));
    ASSERT_BSONOBJ_EQ(BSON("" << "unittest.someCollection"),
                      DocumentSourceChangeStream::getNsMatchObjForChangeStream(expCtx));

    ASSERT_EQ("^someCollection$", DocumentSourceChangeStream::getCollRegexForChangeStream(expCtx));
    ASSERT_BSONOBJ_EQ(BSON("" << "someCollection"),
                      DocumentSourceChangeStream::getCollMatchObjForChangeStream(expCtx));

    ASSERT_EQ("^unittest\\.\\$cmd$",
              DocumentSourceChangeStream::getCmdNsRegexForChangeStream(expCtx));
    ASSERT_BSONOBJ_EQ(BSON("" << "unittest.$cmd"),
                      DocumentSourceChangeStream::getCmdNsMatchObjForChangeStream(expCtx));
}

// Builds an insert oplog entry BSON for the given namespace so that we can exercise the oplog match
// expression's namespace matching directly.
namespace {
BSONObj makeInsertOplogEntryBSON(std::string_view ns) {
    return makeOplogEntry(OpTypeEnum::kInsert,
                          NamespaceString::createNamespaceString_forTest(boost::none, ns),
                          BSON("_id" << 0))
        .getEntry()
        .toBSON();
}
}  // namespace

// The oplog match stage of a single-collection change stream must match the watched collection's
// namespace exactly (case-sensitively), and must not match a namespace that differs only in case.
// This must hold regardless of the pipeline's collation.
TEST_F(ChangeStreamStageTest, OplogMatchNamespaceIsCaseSensitiveWithoutCollation) {
    const std::vector<BSONObj> rawPipeline = {BSON("$changeStream" << BSONObj())};

    auto pipeline =
        buildTestPipelineForCollection(rawPipeline, "unittests.change_stream_case_sensitive");

    auto oplogMatchStage =
        getStageFromPipeline<DocumentSourceChangeStreamOplogMatch>(pipeline.get());
    ASSERT_NE(nullptr, oplogMatchStage);

    const auto* matchExpr = oplogMatchStage->getMatchExpression();

    // An insert into the exact namespace is matched.
    ASSERT_TRUE(exec::matcher::matchesBSON(
        matchExpr, makeInsertOplogEntryBSON("unittests.change_stream_case_sensitive")));

    // An insert into a namespace that only differs in case is not matched.
    ASSERT_FALSE(exec::matcher::matchesBSON(
        matchExpr, makeInsertOplogEntryBSON("unittests.cHaNgE_sTrEaM_cAsE_sEnSiTiVe")));
}

// Same as above, but the change stream pipeline runs with a custom, case-insensitive collation
// (modeled by the "to lower string" mock collator). The oplog namespace matching must remain
// case-sensitive, because the collation must only apply to the generated change events and not to
// the scan over the oplog. This is the scenario exercised by jstests/change_streams/collation.js.
TEST_F(ChangeStreamStageTest, OplogMatchNamespaceIsCaseSensitiveWithCustomCollation) {
    getExpCtx()->setCollator(
        std::make_shared<CollatorInterfaceMock>(CollatorInterfaceMock::MockType::kToLowerString));

    const std::vector<BSONObj> rawPipeline = {BSON("$changeStream" << BSONObj())};

    auto pipeline =
        buildTestPipelineForCollection(rawPipeline, "unittests.change_stream_case_insensitive");

    auto oplogMatchStage =
        getStageFromPipeline<DocumentSourceChangeStreamOplogMatch>(pipeline.get());
    ASSERT_NE(nullptr, oplogMatchStage);

    const auto* matchExpr = oplogMatchStage->getMatchExpression();

    // An insert into the exact namespace is matched.
    ASSERT_TRUE(exec::matcher::matchesBSON(
        matchExpr, makeInsertOplogEntryBSON("unittests.change_stream_case_insensitive")));

    // An insert into a namespace that only differs in case must not be matched, even though the
    // case-insensitive collation would otherwise consider the two namespaces equal.
    ASSERT_FALSE(exec::matcher::matchesBSON(
        matchExpr, makeInsertOplogEntryBSON("unittests.cHaNgE_sTrEaM_cAsE_iNsEnSiTiVe")));

    // An insert into an entirely different namespace is not matched either.
    ASSERT_FALSE(exec::matcher::matchesBSON(
        matchExpr, makeInsertOplogEntryBSON("unittests.some_other_collection")));
}

// The transaction unwind stage applies a filter to the individual operations extracted from
// transaction oplog entries. Just like the oplog $match, this filter must match the watched
// collection's namespace case-sensitively, even when the change stream pipeline runs with a custom,
// case-insensitive collation. In a sharded cluster the shard parses this filter using the
// collection's collation, so without stripping the collator the namespace comparison would
// incorrectly match a namespace that only differs in case. This is the scenario exercised by
// jstests/change_streams/collation.js in the multi-statement transaction passthrough suites.
TEST_F(ChangeStreamStageTest, UnwindTransactionNamespaceIsCaseSensitiveWithCustomCollation) {
    getExpCtx()->setCollator(
        std::make_shared<CollatorInterfaceMock>(CollatorInterfaceMock::MockType::kToLowerString));

    const std::vector<BSONObj> rawPipeline = {BSON("$changeStream" << BSONObj())};

    auto pipeline =
        buildTestPipelineForCollection(rawPipeline, "unittests.change_stream_case_insensitive");

    auto unwindTransactionStage =
        getStageFromPipeline<DocumentSourceChangeStreamUnwindTransaction>(pipeline.get());
    ASSERT_NE(nullptr, unwindTransactionStage);

    const auto* matchExpr = unwindTransactionStage->getMatchExpression();

    // An insert into the exact namespace is matched.
    ASSERT_TRUE(exec::matcher::matchesBSON(
        matchExpr, makeInsertOplogEntryBSON("unittests.change_stream_case_insensitive")));

    // An insert into a namespace that only differs in case must not be matched, even though the
    // custom collation would otherwise consider the two namespaces equal.
    ASSERT_FALSE(exec::matcher::matchesBSON(
        matchExpr, makeInsertOplogEntryBSON("unittests.cHaNgE_sTrEaM_cAsE_iNsEnSiTiVe")));

    // An insert into an entirely different namespace is not matched either.
    ASSERT_FALSE(exec::matcher::matchesBSON(
        matchExpr, makeInsertOplogEntryBSON("unittests.some_other_collection")));
}

TEST_F(ChangeStreamStageTest, ChangeStreamBuiltInRegexesSingleDatabase) {
    auto expCtx = getExpCtx();

    auto nss = NamespaceString::makeCollectionlessAggregateNSS(
        NamespaceString::createNamespaceString_forTest("unittest"sv).dbName());
    expCtx->setNamespaceString(nss);

    ASSERT_EQ(fmt::format("^unittest\\.{}", DocumentSourceChangeStream::kRegexAllCollections),
              DocumentSourceChangeStream::getNsRegexForChangeStream(expCtx));
    ASSERT_BSONOBJ_EQ(
        BSON("" << BSONRegEx(
                 fmt::format("^unittest\\.{}", DocumentSourceChangeStream::kRegexAllCollections))),
        DocumentSourceChangeStream::getNsMatchObjForChangeStream(expCtx));

    ASSERT_EQ("^unittest\\.system\\.views$",
              DocumentSourceChangeStream::getViewNsRegexForChangeStream(expCtx));
    ASSERT_BSONOBJ_EQ(BSON("" << "unittest.system.views"),
                      DocumentSourceChangeStream::getViewNsMatchObjForChangeStream(expCtx));

    ASSERT_EQ(fmt::format("^{}", DocumentSourceChangeStream::kRegexAllCollections),
              DocumentSourceChangeStream::getCollRegexForChangeStream(expCtx));
    ASSERT_BSONOBJ_EQ(
        BSON("" << BSONRegEx(fmt::format("^{}", DocumentSourceChangeStream::kRegexAllCollections))),
        DocumentSourceChangeStream::getCollMatchObjForChangeStream(expCtx));

    ASSERT_EQ("^unittest\\.\\$cmd$",
              DocumentSourceChangeStream::getCmdNsRegexForChangeStream(expCtx));
    ASSERT_BSONOBJ_EQ(BSON("" << "unittest.$cmd"),
                      DocumentSourceChangeStream::getCmdNsMatchObjForChangeStream(expCtx));
}

TEST_F(ChangeStreamStageTest, ChangeStreamBuiltInRegexesWholeCluster) {
    auto expCtx = getExpCtx();

    auto nss = NamespaceString::createNamespaceString_forTest("admin"sv);
    expCtx->setNamespaceString(nss);

    ASSERT_EQ(fmt::format("{}\\.{}",
                          DocumentSourceChangeStream::kRegexAllDBs,
                          DocumentSourceChangeStream::kRegexAllCollections),
              DocumentSourceChangeStream::getNsRegexForChangeStream(expCtx));
    ASSERT_BSONOBJ_EQ(
        BSON("" << BSONRegEx(fmt::format("{}\\.{}",
                                         DocumentSourceChangeStream::kRegexAllDBs,
                                         DocumentSourceChangeStream::kRegexAllCollections))),
        DocumentSourceChangeStream::getNsMatchObjForChangeStream(expCtx));

    ASSERT_EQ(fmt::format("{}\\.system\\.views$", DocumentSourceChangeStream::kRegexAllDBs),
              DocumentSourceChangeStream::getViewNsRegexForChangeStream(expCtx));
    ASSERT_BSONOBJ_EQ(
        BSON("" << BSONRegEx(fmt::format(
                 "{}\\.system\\.views$",
                 DocumentSourceChangeStream::DocumentSourceChangeStream::kRegexAllDBs))),
        DocumentSourceChangeStream::getViewNsMatchObjForChangeStream(expCtx));

    ASSERT_EQ(fmt::format("^{}", DocumentSourceChangeStream::kRegexAllCollections),
              DocumentSourceChangeStream::getCollRegexForChangeStream(expCtx));
    ASSERT_BSONOBJ_EQ(
        BSON("" << BSONRegEx(fmt::format("^{}", DocumentSourceChangeStream::kRegexAllCollections))),
        DocumentSourceChangeStream::getCollMatchObjForChangeStream(expCtx));

    ASSERT_EQ(fmt::format("{}\\.{}",
                          DocumentSourceChangeStream::kRegexAllDBs,
                          DocumentSourceChangeStream::kRegexCmdColl),
              DocumentSourceChangeStream::getCmdNsRegexForChangeStream(expCtx));
    ASSERT_BSONOBJ_EQ(BSON("" << BSONRegEx(fmt::format("{}\\.{}",
                                                       DocumentSourceChangeStream::kRegexAllDBs,
                                                       DocumentSourceChangeStream::kRegexCmdColl))),
                      DocumentSourceChangeStream::getCmdNsMatchObjForChangeStream(expCtx));
}

TEST_F(ChangeStreamStageTest, CreatingChangeStreamSucceedsWithValidVersions) {
    getExpCtx()->setInRouter(true);

    unittest::ServerParameterGuard preciseShardTargetingEnabler(
        "featureFlagChangeStreamPreciseShardTargeting", true);
    unittest::ServerParameterGuard changeStreamReaderV2Enabler("featureFlagChangeStreamReaderV2",
                                                               true);

    ScopedChangeStreamReaderBuilderMock readerBuilder(
        std::make_unique<ChangeStreamReaderBuilderMock>());
    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock(AllocationToShardsStatus::kOk);

    // Versions "v1", "v2" are supported.
    std::array<boost::optional<std::string_view>, 3> versions = {boost::none, "v1"sv, "v2"sv};

    for (auto version : versions) {
        BSONObj spec;
        if (version.has_value()) {
            spec = BSON("$changeStream" << BSON("version" << *version));
        } else {
            spec = BSON("$changeStream" << BSONObj());
        }

        auto pipeline = DSChangeStream::createFromBson(spec.firstElement(), getExpCtx());
        ASSERT_FALSE(pipeline.empty());

        bool found = false;
        for (auto& stage : pipeline) {
            if (stage->isInstanceOf<DocumentSourceChangeStreamTransform>()) {
                // Serialize the stage to BSON and read back the "version" field.
                std::vector<Value> serialization;
                stage->serializeToArray(serialization);

                ASSERT_EQ(serialization.size(), 1UL);
                ASSERT_EQ(serialization[0].getType(), BSONType::object);

                if (version.has_value()) {
                    ASSERT_EQ(*version,
                              serialization[0]
                                  .getDocument()
                                  .getField(DocumentSourceChangeStreamTransform::kStageName)
                                  .getDocument()
                                  .getField("version"sv)
                                  .getStringData());
                    ASSERT_EQ(idl::deserialize<ChangeStreamReaderVersionEnum>(*version),
                              getExpCtx()->getChangeStreamSpec()->getVersion());
                } else {
                    // No version specified: with the precise shard targeting feature flag enabled
                    // and on a router, this defaults to v2.
                    ASSERT_EQ("v2",
                              serialization[0]
                                  .getDocument()
                                  .getField(DocumentSourceChangeStreamTransform::kStageName)
                                  .getDocument()
                                  .getField("version"sv)
                                  .getStringData());
                    ASSERT_EQ(ChangeStreamReaderVersionEnum::kV2,
                              getExpCtx()->getChangeStreamSpec()->getVersion());
                }
                found = true;
            }
        }
        ASSERT_TRUE(found);
    }
}

// 'updateLookupTarget' is internal: it is omitted from the serialized spec when unset, and the
// unset case resolves to kNamespace in code via change_stream::effectiveUpdateLookupTarget().
TEST_F(ChangeStreamStageTest, UpdateLookupTargetSerializationOmitsUnsetField) {
    auto serializeChangeStreamSpec = [&](BSONObj spec) {
        auto pipeline = DSChangeStream::createFromBson(spec.firstElement(), getExpCtx());
        ASSERT_FALSE(pipeline.empty());

        for (auto& stage : pipeline) {
            if (stage->isInstanceOf<DocumentSourceChangeStreamTransform>()) {
                std::vector<Value> serialization;
                stage->serializeToArray(serialization);
                ASSERT_EQ(serialization.size(), 1UL);
                ASSERT_EQ(serialization[0].getType(), BSONType::object);
                return serialization[0]
                    .getDocument()
                    .getField(DocumentSourceChangeStreamTransform::kStageName)
                    .getDocument();
            }
        }
        MONGO_UNREACHABLE;
    };

    auto unset = serializeChangeStreamSpec(BSON("$changeStream" << BSONObj()));
    ASSERT_TRUE(unset.getField("updateLookupTarget"sv).missing());

    auto updateLookupOnly =
        serializeChangeStreamSpec(BSON("$changeStream" << BSON("fullDocument" << "updateLookup")));
    ASSERT_TRUE(updateLookupOnly.getField("updateLookupTarget"sv).missing());

    auto set = serializeChangeStreamSpec(
        BSON("$changeStream" << BSON("fullDocument" << "updateLookup"
                                                    << "updateLookupTarget" << "uuid")));
    ASSERT_EQ("uuid", set.getField("updateLookupTarget"sv).getStringData());
}

TEST_F(ChangeStreamStageTest, CreatingChangeStreamSucceedsWithoutAnyVersion) {
    // Do not specify "version" at all.
    auto spec = BSON("$changeStream" << BSONObj());

    auto pipeline = DSChangeStream::createFromBson(spec.firstElement(), getExpCtx());
    ASSERT_FALSE(pipeline.empty());

    ASSERT_EQ(ChangeStreamReaderVersionEnum::kV1, getExpCtx()->getChangeStreamSpec()->getVersion());
}

TEST_F(ChangeStreamStageTest, CreatingChangestreamFailsWithInvalidVersions) {
    // Test a bunch of unsupported versions.
    for (auto version : {"v3", "v0", "V1", "", "1", "2"}) {
        auto spec = BSON("$changeStream" << BSON("version" << version));

        ASSERT_THROWS_CODE(DSChangeStream::createFromBson(spec.firstElement(), getExpCtx()),
                           AssertionException,
                           ErrorCodes::BadValue);
    }
}

TEST_F(ChangeStreamStageTest, ShowEndOfTransactionRejectsResumeTokenVersion1) {
    unittest::ServerParameterGuard eotFlag("featureFlagEndOfTransactionChangeEventSynthesis", true);

    // A v1 high-water-mark token is rejected as well, so that consumers see the failure
    // consistently regardless of the kind of v1 token they resume from.
    for (auto mode : {"whenAvailable", "required"}) {
        for (auto resumeOption : {"resumeAfter", "startAfter"}) {
            auto v1Spec = BSON(
                DSChangeStream::kStageName << BSON(
                    "showEndOfTransaction"
                    << mode << resumeOption
                    << ResumeToken::makeHighWaterMarkToken(kDefaultTs, 1 /* version */).toBSON()));
            ASSERT_THROWS_CODE(DSChangeStream::createFromBson(v1Spec.firstElement(), getExpCtx()),
                               AssertionException,
                               ErrorCodes::InvalidOptions);
        }
    }

    // A v2 token is accepted.
    auto v2Spec = BSON(DSChangeStream::kStageName
                       << BSON("showEndOfTransaction"
                               << "whenAvailable"
                               << "resumeAfter"
                               << ResumeToken::makeHighWaterMarkToken(kDefaultTs, 2).toBSON()));
    ASSERT_DOES_NOT_THROW(DSChangeStream::createFromBson(v2Spec.firstElement(), getExpCtx()));

    // Without showEndOfTransaction, a v1 token is still accepted.
    auto offSpec =
        BSON(DSChangeStream::kStageName
             << BSON("resumeAfter" << ResumeToken::makeHighWaterMarkToken(kDefaultTs, 1).toBSON()));
    ASSERT_DOES_NOT_THROW(DSChangeStream::createFromBson(offSpec.firstElement(), getExpCtx()));
}

TEST_F(ChangeStreamStageTest, ShowEndOfTransactionRejectsEventResumeTokenVersion1) {
    unittest::ServerParameterGuard eotFlag("featureFlagEndOfTransactionChangeEventSynthesis", true);

    // Builds an event (non high-water-mark) resume token of the given version.
    const auto makeEventToken = [&](int version) {
        ResumeTokenData tokenData{kDefaultTs,
                                  version,
                                  0 /* txnOpIndex */,
                                  testUuid(),
                                  Value(Document{{"operationType", DSChangeStream::kInsertOpType},
                                                 {"documentKey", Document{{"_id", 1}}}})};
        ASSERT_EQ(tokenData.tokenType, ResumeTokenData::kEventToken);
        return ResumeToken(tokenData).toBSON();
    };
    const auto v1Token = makeEventToken(1);
    const auto v2Token = makeEventToken(2);

    for (auto resumeOption : {"resumeAfter", "startAfter"}) {
        for (auto mode : {"whenAvailable", "required"}) {
            // A v1 event token cannot be used with endOfTransaction events.
            auto v1Spec = BSON(DSChangeStream::kStageName
                               << BSON("showEndOfTransaction" << mode << resumeOption << v1Token));
            ASSERT_THROWS_CODE(DSChangeStream::createFromBson(v1Spec.firstElement(), getExpCtx()),
                               AssertionException,
                               ErrorCodes::InvalidOptions);

            // A v2 event token is accepted.
            auto v2Spec = BSON(DSChangeStream::kStageName
                               << BSON("showEndOfTransaction" << mode << resumeOption << v2Token));
            ASSERT_DOES_NOT_THROW(
                DSChangeStream::createFromBson(v2Spec.firstElement(), getExpCtx()));
        }

        // Without showEndOfTransaction, a v1 event token is still accepted.
        auto offSpec = BSON(DSChangeStream::kStageName << BSON(resumeOption << v1Token));
        ASSERT_DOES_NOT_THROW(DSChangeStream::createFromBson(offSpec.firstElement(), getExpCtx()));
    }
}

// Tests that change stream reader version v1 is selected when the change stream is not opened on a
// router, despite "v2" being explicitly requested.
TEST_F(ChangeStreamStageTest, SelectsChangeStreamReaderVersionV1WhenNotOnRouter) {
    getExpCtx()->setInRouter(false);

    unittest::ServerParameterGuard preciseShardTargetingEnabler(
        "featureFlagChangeStreamPreciseShardTargeting", true);

    const BSONObj spec = BSON("$changeStream" << BSON("version" << "v2"));

    auto pipeline = DSChangeStream::createFromBson(spec.firstElement(), getExpCtx());
    ASSERT_FALSE(pipeline.empty());
    ASSERT_EQ(ChangeStreamReaderVersionEnum::kV1, getExpCtx()->getChangeStreamSpec()->getVersion());
}

// Tests that change stream reader version v1 is selected when the feature flag for SPM-1941 is not
// enabled, despite "v2" being explicitly requested.
TEST_F(ChangeStreamStageTest, SelectsChangeStreamReaderVersionV1WhenFeatureFlagIsDisabled) {
    getExpCtx()->setInRouter(true);

    unittest::ServerParameterGuard preciseShardTargetingEnabler(
        "featureFlagChangeStreamPreciseShardTargeting", false);

    const BSONObj spec = BSON("$changeStream" << BSON("version" << "v2"));

    auto pipeline = DSChangeStream::createFromBson(spec.firstElement(), getExpCtx());
    ASSERT_FALSE(pipeline.empty());
    ASSERT_EQ(ChangeStreamReaderVersionEnum::kV1, getExpCtx()->getChangeStreamSpec()->getVersion());
}

// Tests that change stream reader version v2 is selected when an all-database change stream is
// opened
TEST_F(ChangeStreamStageTest, SelectsChangeStreamReaderVersionV2ForAllDatabasesChangeStream) {
    getExpCtx()->setInRouter(true);

    // Opening a change stream on the "admin" namespace triggers opening an all-databases change
    // stream.
    getExpCtx()->setNamespaceString(
        NamespaceString::createNamespaceString_forTest("admin.$cmd.aggregate"));

    unittest::ServerParameterGuard preciseShardTargetingEnabler(
        "featureFlagChangeStreamPreciseShardTargeting", true);
    unittest::ServerParameterGuard changeStreamReaderV2Enabler("featureFlagChangeStreamReaderV2",
                                                               true);
    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;
    ScopedChangeStreamReaderBuilderMock readerBuilder(
        std::make_unique<ChangeStreamReaderBuilderMock>());

    const BSONObj spec =
        BSON("$changeStream" << BSON("version" << "v2" << "allChangesForCluster" << true));

    auto pipeline = DSChangeStream::createFromBson(spec.firstElement(), getExpCtx());
    ASSERT_FALSE(pipeline.empty());
    ASSERT_EQ(ChangeStreamReaderVersionEnum::kV2, getExpCtx()->getChangeStreamSpec()->getVersion());
}

// Tests that change stream reader version v2 is selected when a database-level change stream is
// opened.
TEST_F(ChangeStreamStageTest, SelectsChangeStreamReaderVersionV2ForDatabaseLevelChangeStream) {
    getExpCtx()->setInRouter(true);

    getExpCtx()->setNamespaceString(
        NamespaceString::createNamespaceString_forTest("testDB.$cmd.aggregate"));

    unittest::ServerParameterGuard preciseShardTargetingEnabler(
        "featureFlagChangeStreamPreciseShardTargeting", true);
    unittest::ServerParameterGuard changeStreamReaderV2Enabler("featureFlagChangeStreamReaderV2",
                                                               true);
    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;
    ScopedChangeStreamReaderBuilderMock readerBuilder(
        std::make_unique<ChangeStreamReaderBuilderMock>());

    auto spec = BSON("$changeStream" << BSON("version" << "v2"));
    auto pipeline = DSChangeStream::createFromBson(spec.firstElement(), getExpCtx());
    ASSERT_FALSE(pipeline.empty());
    ASSERT_EQ(ChangeStreamReaderVersionEnum::kV2, getExpCtx()->getChangeStreamSpec()->getVersion());
}

// Test that creating a v2 change stream reader pipeline will fail if no valid
// 'ChangeStreamReaderBuilder' instance is set in the global ServiceContext.
using ChangeStreamStageTestDeathTest = ChangeStreamStageTest;
DEATH_TEST_REGEX_F(ChangeStreamStageTestDeathTest,
                   CreatingChangeStreamFailsWithV2VersionWithoutReaderBuilderInstance,
                   "Tripwire assertion.*10743904") {
    getExpCtx()->setInRouter(true);

    unittest::ServerParameterGuard preciseShardTargetingEnabler(
        "featureFlagChangeStreamPreciseShardTargeting", true);
    unittest::ServerParameterGuard changeStreamReaderV2Enabler("featureFlagChangeStreamReaderV2",
                                                               true);
    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;

    // Intentionally set the global 'ChangeStreamReaderBuilder' instance to a nullptr.
    ScopedChangeStreamReaderBuilderMock readerBuilder(nullptr);

    auto spec = BSON("$changeStream" << BSON("version" << "v2"));

    ASSERT_THROWS_CODE(DSChangeStream::createFromBson(spec.firstElement(), getExpCtx()),
                       AssertionException,
                       10743904);
}

// Test that creating a v2 change stream reader pipeline will fail if no valid
// 'DataToShardsAllocationQueryService' instance is set in the global ServiceContext.
DEATH_TEST_REGEX_F(
    ChangeStreamStageTestDeathTest,
    CreatingChangeStreamFailsWithV2VersionWithoutDataToShardsAllocationQueryServiceInstance,
    "Tripwire assertion.*10743906") {
    getExpCtx()->setInRouter(true);

    unittest::ServerParameterGuard preciseShardTargetingEnabler(
        "featureFlagChangeStreamPreciseShardTargeting", true);
    unittest::ServerParameterGuard changeStreamReaderV2Enabler("featureFlagChangeStreamReaderV2",
                                                               true);

    // Intentionally set the global 'DataToShardsAllocationQueryService' instance to a nullptr.
    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock(nullptr);

    ScopedChangeStreamReaderBuilderMock readerBuilder(
        std::make_unique<ChangeStreamReaderBuilderMock>());

    auto spec = BSON("$changeStream" << BSON("version" << "v2"));

    ASSERT_THROWS_CODE(DSChangeStream::createFromBson(spec.firstElement(), getExpCtx()),
                       AssertionException,
                       10743906);
}

// Test that 'supportedEvents' are registered in the change stream transform stage for v2 change
// stream readers.
TEST_F(ChangeStreamStageTest, CreatingV2ChangeStreamRegistersSupportedEvents) {
    unittest::ServerParameterGuard preciseShardTargetingEnabler(
        "featureFlagChangeStreamPreciseShardTargeting", true);
    unittest::ServerParameterGuard changeStreamReaderV2Enabler("featureFlagChangeStreamReaderV2",
                                                               true);

    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;

    const ChangeStreamEventTransformation::SupportedEvents expectedEvents = {
        "moveChunk"sv, "namespacePlacementChanged"sv, "movePrimary"sv};

    ScopedChangeStreamReaderBuilderMock readerBuilder(
        std::make_unique<ChangeStreamReaderBuilderMock>(
            [](OperationContext* opCtx, const ChangeStream& changeStream) { return nullptr; },
            [](OperationContext* opCtx, const ChangeStream& changeStream) { return BSONObj(); },
            [&](OperationContext* opCtx, const ChangeStream& changeStream) {
                return std::set<std::string>{expectedEvents.begin(), expectedEvents.end()};
            }));

    const StringDataSet noopEvents = {DocumentSourceChangeStream::kShardCollectionOpType,
                                      DocumentSourceChangeStream::kMigrateLastChunkFromShardOpType,
                                      DocumentSourceChangeStream::kRefineCollectionShardKeyOpType,
                                      DocumentSourceChangeStream::kReshardCollectionOpType,
                                      DocumentSourceChangeStream::kReshardBeginOpType,
                                      DocumentSourceChangeStream::kReshardBlockingWritesOpType,
                                      DocumentSourceChangeStream::kReshardDoneCatchUpOpType,
                                      DocumentSourceChangeStream::kEndOfTransactionOpType};

    const std::vector<BSONObj> rawPipeline = {
        BSON("$changeStream" << BSON("version" << "v2")),
    };

    auto pipeline = buildTestPipelineForCollection(rawPipeline);

    auto transformStage = getStageFromPipeline<DocumentSourceChangeStreamTransform>(pipeline.get());
    ASSERT_NE(nullptr, transformStage);

    const auto& actualEvents = transformStage->getSupportedEvents_forTest();
    ASSERT_GTE(actualEvents.size(), expectedEvents.size());

    for (auto& eventName : actualEvents) {
        ASSERT_TRUE(noopEvents.contains(eventName) || expectedEvents.contains(eventName))
            << "unknown event " << eventName;
    }
}

// Test that the match expression for the supportedEvents is registered in the change stream oplog
// match stage for v2 change stream readers.
TEST_F(ChangeStreamStageTest, CreatingV2ChangeStreamRegistersOplogMatchFilterForSupportedEvents) {
    unittest::ServerParameterGuard preciseShardTargetingEnabler(
        "featureFlagChangeStreamPreciseShardTargeting", true);
    unittest::ServerParameterGuard changeStreamReaderV2Enabler("featureFlagChangeStreamReaderV2",
                                                               true);

    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;

    const ChangeStreamEventTransformation::SupportedEvents expectedEvents = {
        "moveChunk"sv, "namespacePlacementChanged"sv, "movePrimary"sv};

    // Build oplog match expression for supported events.
    BSONObj filter = [&]() {
        BSONArrayBuilder bab;
        for (auto& eventName : expectedEvents) {
            bab.append(BSON("o2." + std::string{eventName} << BSON("$exists" << true)));
        }
        bab.done();
        return BSON(
            "$and" << BSON_ARRAY(BSON("op" << BSON("$eq" << "n")) << BSON("$or" << bab.arr())));
    }();
    const auto filterMatchExpression =
        MatchExpressionParser::parseAndNormalize(filter, getExpCtx());

    ScopedChangeStreamReaderBuilderMock readerBuilder(
        std::make_unique<ChangeStreamReaderBuilderMock>(
            [](OperationContext* opCtx, const ChangeStream& changeStream) { return nullptr; },
            [&](OperationContext* opCtx, const ChangeStream& changeStream) { return filter; },
            [&](OperationContext* opCtx, const ChangeStream& changeStream) {
                return std::set<std::string>{expectedEvents.begin(), expectedEvents.end()};
            }));

    const std::vector<BSONObj> rawPipeline = {
        BSON("$changeStream" << BSON("version" << "v2")),
    };

    auto pipeline = buildTestPipelineForCollection(rawPipeline);

    auto oplogMatchStage =
        getStageFromPipeline<DocumentSourceChangeStreamOplogMatch>(pipeline.get());
    ASSERT_NE(nullptr, oplogMatchStage);

    // Check that the overall oplog match expression contains the expected match expression as a
    // subpart. We use the stringified versions of the match expressions for testing here, which is
    // not great but should be good enough for testing purposes.
    ASSERT_TRUE(str::contains(oplogMatchStage->getMatchExpression()->serialize().toString(),
                              filterMatchExpression->serialize().toString()));
}

// Test that the control events filter for data shards is correctly registered in the change stream
// unwind transaction stage for v2 change stream readers.
TEST_F(ChangeStreamStageTest, CreatingV2ChangeStreamRegistersUnwindFilterForDataShard) {
    unittest::ServerParameterGuard preciseShardTargetingEnabler(
        "featureFlagChangeStreamPreciseShardTargeting", true);
    unittest::ServerParameterGuard changeStreamReaderV2Enabler("featureFlagChangeStreamReaderV2",
                                                               true);

    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;

    // Build control events filter.
    BSONObj filter = BSON("$or" << BSON_ARRAY(BSON("a" << 1 << "b" << 2) << BSON("foo" << "bar")));

    const auto filterMatchExpression =
        MatchExpressionParser::parseAndNormalize(filter, getExpCtx());
    ASSERT_EQ(MatchExpression::MatchType::OR, filterMatchExpression->matchType());

    // Set up a set of match expressions we want to find later.
    stdx::unordered_set<std::string> branchesToFind;
    for (auto& child :
         static_cast<const OrMatchExpression*>(filterMatchExpression.get())->getChildren()) {
        branchesToFind.insert(child->serialize().toString());
    }

    ScopedChangeStreamReaderBuilderMock readerBuilder(
        std::make_unique<ChangeStreamReaderBuilderMock>(
            [](OperationContext* opCtx, const ChangeStream& changeStream) { return nullptr; },
            [&](OperationContext* opCtx, const ChangeStream& changeStream) { return filter; },
            [&](OperationContext* opCtx, const ChangeStream& changeStream) {
                return std::set<std::string>{};
            }));

    const std::vector<BSONObj> rawPipeline = {
        BSON("$changeStream" << BSON("version" << "v2")),
    };

    auto pipeline = buildTestPipelineForCollection(rawPipeline);

    auto unwindTransactionStage =
        getStageFromPipeline<DocumentSourceChangeStreamUnwindTransaction>(pipeline.get());
    ASSERT_NE(nullptr, unwindTransactionStage);

    // The overall match expression must be a logical OR.
    auto matchExpression = unwindTransactionStage->getMatchExpression();
    ASSERT_EQ(MatchExpression::MatchType::OR, matchExpression->matchType());

    // Assert that one of the logical OR's branches is equal to the control events filter above.
    auto orMatchExpression = static_cast<const OrMatchExpression*>(matchExpression);
    for (auto& child : orMatchExpression->getChildren()) {
        branchesToFind.erase(child->serialize().toString());
    }

    // All sub-branches of the control events filter's logical OR should have been found.
    ASSERT_EQ(stdx::unordered_set<std::string>{}, branchesToFind);
}

// Test that the calling 'buildControlEventsFilterForDataShard' fails for change stream reader
// versions unequal to v2.
DEATH_TEST_REGEX_F(ChangeStreamStageTestDeathTest,
                   BuildControlEventsFilterForDataShardFailsWhenCallingForNonV2ChangeStreamReaders,
                   "Tripwire assertion.*10743901") {
    // Set version v1 in the change stream spec of the ExpressionContext.
    // 'getChangeStreamSpec()' returns a const reference, so we need to make a copy of it.
    auto spec = getExpCtx()->getChangeStreamSpec();
    spec->setVersion(ChangeStreamReaderVersionEnum::kV1);
    getExpCtx()->setChangeStreamSpec(spec);

    ASSERT_THROWS_CODE(change_stream_filter::buildControlEventsFilterForDataShard(getExpCtx()),
                       AssertionException,
                       10743901);
}

// Test that the control events filter for a data shard in v2 change stream readers is as expected.
TEST_F(ChangeStreamStageTest,
       BuildControlEventsFilterForDataShardReturnsCorrectFilterForV2ChangeStream) {
    unittest::ServerParameterGuard preciseShardTargetingEnabler(
        "featureFlagChangeStreamPreciseShardTargeting", true);

    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;

    BSONObj expectedFilter =
        BSON("$or" << BSON_ARRAY(BSON("a" << 1 << "b" << 2) << BSON("foo" << "bar")));

    ScopedChangeStreamReaderBuilderMock readerBuilder(
        std::make_unique<ChangeStreamReaderBuilderMock>(
            [](OperationContext* opCtx, const ChangeStream& changeStream) { return nullptr; },
            [&](OperationContext* opCtx, const ChangeStream& changeStream) {
                return expectedFilter;
            }));

    // Set version v2 in the change stream spec of the ExpressionContext.
    // 'getChangeStreamSpec()' returns a const reference, so we need to make a copy of it.
    auto spec = getExpCtx()->getChangeStreamSpec();
    spec->setVersion(ChangeStreamReaderVersionEnum::kV2);
    getExpCtx()->setChangeStreamSpec(spec);

    BSONObj actualFilter = change_stream_filter::buildControlEventsFilterForDataShard(getExpCtx());
    ASSERT_BSONOBJ_EQ(expectedFilter, actualFilter);
}

// Test that the transaction filter for v1 change streams is as expected.
TEST_F(ChangeStreamStageTest, BuildTransactionFilterForV1ChangeStream) {
    // Set version v1 in the change stream spec of the ExpressionContext.
    // 'getChangeStreamSpec()' returns a const reference, so we need to make a copy of it.
    auto spec = getExpCtx()->getChangeStreamSpec();
    spec->setVersion(ChangeStreamReaderVersionEnum::kV1);
    getExpCtx()->setChangeStreamSpec(spec);

    const auto checkFilter = [&](const std::string& expected) {
        std::vector<BSONObj> backingBsonObjs;
        auto actualFilter =
            change_stream_filter::buildTransactionFilter(getExpCtx(), nullptr, backingBsonObjs);
        ASSERT_BSONOBJ_EQ_AUTO(expected, actualFilter->serialize());
    };

    // The 'o2.endOfTransaction' predicate is only added on the legacy endOfTransaction path.
    const std::string expectedWithoutEndOfTransaction = R"(
{
    "$or": [
        {
            "$and": [
                {
                    "$or": [
                        {
                            "o.applyOps": {
                                "$elemMatch": {
                                    "$and": [
                                        {
                                            "$or": [
                                                {
                                                    "o.create": {
                                                        "$eq": "change_stream"
                                                    }
                                                },
                                                {
                                                    "o.createIndexes": {
                                                        "$eq": "change_stream"
                                                    }
                                                }
                                            ]
                                        },
                                        {
                                            "ns": {
                                                "$eq": "unittests.$cmd"
                                            }
                                        }
                                    ]
                                }
                            }
                        },
                        {
                            "o.applyOps.ns": {
                                "$eq": "unittests.change_stream"
                            }
                        },
                        {
                            "prevOpTime": {
                                "$not": {
                                    "$eq": {
                                        "ts": {"$timestamp":{"t":0,"i":0}},
                                        "t": -1
                                    }
                                }
                            }
                        }
                    ]
                },
                {
                    "op": {
                        "$eq": "c"
                    }
                },
                {
                    "o.partialTxn": {
                        "$not": {
                            "$eq": true
                        }
                    }
                },
                {
                    "o.prepare": {
                        "$not": {
                            "$eq": true
                        }
                    }
                },
                {
                    "o.applyOps": {
                        "$type": [
                            4
                        ]
                    }
                }
            ]
        },
        {
            "$and": [
                {
                    "o.commitTransaction": {
                        "$eq": 1
                    }
                },
                {
                    "op": {
                        "$eq": "c"
                    }
                }
            ]
        }
    ]
}
    )";

    // 'kNone': no endOfTransaction opt-in, so the 'o2.endOfTransaction' predicate is not present.
    checkFilter(expectedWithoutEndOfTransaction);

    // 'kNew': the 'featureFlagEndOfTransactionChangeEventSynthesis' feature flag, the server
    // parameter and the 'showEndOfTransaction' opt-in do not add the 'o2.endOfTransaction'
    // predicate.
    {
        spec->setShowEndOfTransaction(ShowEndOfTransactionModeEnum::kWhenAvailable);
        getExpCtx()->setChangeStreamSpec(spec);
        unittest::ServerParameterGuard newEotFlag("featureFlagEndOfTransactionChangeEventSynthesis",
                                                  true);
        unittest::ServerParameterGuard eotParam("allowEndOfTransaction", true);
        checkFilter(expectedWithoutEndOfTransaction);
    }
}

// Test that the transaction filter for v2 change streams is as expected, including the filter for
// the control events.
TEST_F(ChangeStreamStageTest, BuildTransactionFilterForV2ChangeStream) {
    getExpCtx()->setInRouter(true);

    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;

    BSONObj expectedControlEventsFilter =
        BSON("$or" << BSON_ARRAY(BSON("a" << 1 << "b" << 2) << BSON("foo" << "bar")));

    ScopedChangeStreamReaderBuilderMock readerBuilder(
        std::make_unique<ChangeStreamReaderBuilderMock>(
            [](OperationContext* opCtx, const ChangeStream& changeStream) { return nullptr; },
            [&](OperationContext* opCtx, const ChangeStream& changeStream) {
                return expectedControlEventsFilter;
            }));

    // Set version v2 in the change stream spec of the ExpressionContext.
    // 'getChangeStreamSpec()' returns a const reference, so we need to make a copy of it.
    auto spec = getExpCtx()->getChangeStreamSpec();
    spec->setVersion(ChangeStreamReaderVersionEnum::kV2);
    getExpCtx()->setChangeStreamSpec(spec);

    const auto checkFilter = [&](const std::string& expected) {
        std::vector<BSONObj> backingBsonObjs;
        auto actualFilter =
            change_stream_filter::buildTransactionFilter(getExpCtx(), nullptr, backingBsonObjs);
        ASSERT_BSONOBJ_EQ_AUTO(expected, actualFilter->serialize());
    };

    // The 'o2.endOfTransaction' predicate is only added on the legacy endOfTransaction path.
    const std::string expectedWithoutEndOfTransaction = R"(
{
    "$or": [
        {
            "$or": [
                {
                    "$and": [
                        {
                            "$or": [
                                {
                                    "o.applyOps": {
                                        "$elemMatch": {
                                            "$and": [
                                                {
                                                    "$or": [
                                                        {
                                                            "o.create": {
                                                                "$eq": "change_stream"
                                                            }
                                                        },
                                                        {
                                                            "o.createIndexes": {
                                                                "$eq": "change_stream"
                                                            }
                                                        }
                                                    ]
                                                },
                                                {
                                                    "ns": {
                                                        "$eq": "unittests.$cmd"
                                                    }
                                                }
                                            ]
                                        }
                                    }
                                },
                                {
                                    "o.applyOps.ns": {
                                        "$eq": "unittests.change_stream"
                                    }
                                },
                                {
                                    "prevOpTime": {
                                        "$not": {
                                            "$eq": {
                                                "ts": {"$timestamp":{"t":0,"i":0}},
                                                "t": -1
                                            }
                                        }
                                    }
                                }
                            ]
                        },
                        {
                            "op": {
                                "$eq": "c"
                            }
                        },
                        {
                            "o.partialTxn": {
                                "$not": {
                                    "$eq": true
                                }
                            }
                        },
                        {
                            "o.prepare": {
                                "$not": {
                                    "$eq": true
                                }
                            }
                        },
                        {
                            "o.applyOps": {
                                "$type": [
                                    4
                                ]
                            }
                        }
                    ]
                },
                {
                    "$and": [
                        {
                            "o.commitTransaction": {
                                "$eq": 1
                            }
                        },
                        {
                            "op": {
                                "$eq": "c"
                            }
                        }
                    ]
                }
            ]
        },
        {
            "$and": [
                {
                    "o.applyOps": {
                        "$elemMatch": {
                            "$or": [
                                {
                                    "$and": [
                                        {
                                            "a": {
                                                "$eq": 1
                                            }
                                        },
                                        {
                                            "b": {
                                                "$eq": 2
                                            }
                                        }
                                    ]
                                },
                                {
                                    "foo": {
                                        "$eq": "bar"
                                    }
                                }
                            ]
                        }
                    }
                },
                {
                    "op": {
                        "$eq": "c"
                    }
                },
                {
                    "o.partialTxn": {
                        "$not": {
                            "$eq": true
                        }
                    }
                },
                {
                    "o.prepare": {
                        "$not": {
                            "$eq": true
                        }
                    }
                },
                {
                    "o.applyOps": {
                        "$type": [
                            4
                        ]
                    }
                }
            ]
        }
    ]
}
    )";

    // 'kNone': no endOfTransaction opt-in, so the 'o2.endOfTransaction' predicate is not present.
    checkFilter(expectedWithoutEndOfTransaction);

    // 'kNew': the 'featureFlagEndOfTransactionChangeEventSynthesis' feature flag, the server
    // parameter and the 'showEndOfTransaction' opt-in do not add the 'o2.endOfTransaction'
    // predicate.
    {
        spec->setShowEndOfTransaction(ShowEndOfTransactionModeEnum::kWhenAvailable);
        getExpCtx()->setChangeStreamSpec(spec);
        unittest::ServerParameterGuard newEotFlag("featureFlagEndOfTransactionChangeEventSynthesis",
                                                  true);
        unittest::ServerParameterGuard eotParam("allowEndOfTransaction", true);
        checkFilter(expectedWithoutEndOfTransaction);
    }
}

// A user $match on 'clusterTime' is rewritten into a predicate on the oplog 'ts' and pushed into
// the transaction filter. The commit entries of a coordinated (multi-shard) transaction are
// written by different shards at different timestamps, and the synthesized endOfTransaction event
// carries the timestamp of the participant whose commit entry completes the transaction. An
// accounting-bearing commit entry must therefore not be dropped by the clusterTime predicate, or
// the router could not complete the transaction; the predicate is applied to the synthesized event
// on the router instead. The transaction identity predicates still apply, because every
// participant shares the transaction's lsid and txnNumber.
TEST_F(ChangeStreamStageTest, BuildTransactionFilterPreservesAccountingCommitsFromClusterTime) {
    const Timestamp tA(100, 1);
    const Timestamp tB(200, 1);
    ASSERT_LT(tA, tB);

    const TxnNumber txnNumber = 7;

    const auto makeCommitEntry = [&](Timestamp ts, bool accounting, TxnNumber entryTxnNumber) {
        BSONObjBuilder object;
        object.append("commitTransaction", 1);
        if (accounting) {
            object.append("endOfTransactionScopes", BSON("shardId" << "shardA"));
        }
        BSONObjBuilder entry;
        entry.append("op", "c");
        entry.append("ns", "unittests.$cmd");
        entry.append("ts", ts);
        entry.append("o", object.obj());
        entry.append("txnNumber", entryTxnNumber);
        return entry.obj();
    };

    const BSONObj userMatchBson =
        fromjson("{clusterTime: {$gte: Timestamp(200, 1)}, txnNumber: NumberLong(7)}");
    auto userMatch = MatchExpressionParser::parseAndNormalize(userMatchBson, getExpCtx());

    std::vector<BSONObj> backingBsonObjs;
    auto filter =
        change_stream_filter::buildTransactionFilter(getExpCtx(), userMatch.get(), backingBsonObjs);

    // The accounting-bearing commit entry at tA is preserved even though its timestamp fails the
    // clusterTime predicate.
    ASSERT_TRUE(exec::matcher::matchesBSON(filter.get(), makeCommitEntry(tA, true, txnNumber)));
    // The accounting-bearing commit entry at tB matches as well.
    ASSERT_TRUE(exec::matcher::matchesBSON(filter.get(), makeCommitEntry(tB, true, txnNumber)));
    // A non-accounting commit entry at tA is still dropped by the clusterTime predicate.
    ASSERT_FALSE(exec::matcher::matchesBSON(filter.get(), makeCommitEntry(tA, false, txnNumber)));
    // A non-accounting commit entry at tB matches.
    ASSERT_TRUE(exec::matcher::matchesBSON(filter.get(), makeCommitEntry(tB, false, txnNumber)));
    // The transaction identity predicate still applies to accounting-bearing commit entries.
    ASSERT_FALSE(
        exec::matcher::matchesBSON(filter.get(), makeCommitEntry(tA, true, txnNumber + 1)));
}

// Test different values for 'ignoreRemovedShards' when creating a change stream.
TEST_F(ChangeStreamStageTest, SetIgnoreRemovedShards) {
    std::array<boost::optional<bool>, 3> values = {boost::none, true, false};

    for (auto ignoreRemovedShards : values) {
        BSONObj spec;
        if (ignoreRemovedShards.has_value()) {
            spec = BSON("$changeStream" << BSON("ignoreRemovedShards" << *ignoreRemovedShards));
        } else {
            spec = BSON("$changeStream" << BSONObj());
        }

        auto pipeline = DSChangeStream::createFromBson(spec.firstElement(), getExpCtx());
        ASSERT_FALSE(pipeline.empty());

        bool found = false;
        for (auto& stage : pipeline) {
            if (stage->isInstanceOf<DocumentSourceChangeStreamTransform>()) {
                // Serialize the stage to BSON and read back the "version" field.
                std::vector<Value> serialization;
                stage->serializeToArray(serialization);

                ASSERT_EQ(serialization.size(), 1UL);
                ASSERT_EQ(serialization[0].getType(), BSONType::object);

                if (ignoreRemovedShards.has_value()) {
                    ASSERT_EQ(*ignoreRemovedShards,
                              serialization[0]
                                  .getDocument()
                                  .getField(DocumentSourceChangeStreamTransform::kStageName)
                                  .getDocument()
                                  .getField("ignoreRemovedShards"sv)
                                  .getBool());
                } else {
                    ASSERT_TRUE(serialization[0]
                                    .getDocument()
                                    .getField(DocumentSourceChangeStreamTransform::kStageName)
                                    .getDocument()
                                    .getField("ignoreRemovedShards"sv)
                                    .missing());
                }
                found = true;

                // Also test conversion from optional<bool> to 'ChangeStreamReadMode' enum value.
                ChangeStreamReadMode readMode =
                    fromIgnoreRemovedShardsParameter(ignoreRemovedShards);
                ASSERT_EQ(ignoreRemovedShards.value_or(false)
                              ? ChangeStreamReadMode::kIgnoreRemovedShards
                              : ChangeStreamReadMode::kStrict,
                          readMode);
            }
        }
        ASSERT_TRUE(found);
    }
}

TEST_F(ChangeStreamStageTest, TransformInsertDocKeyXAndId) {
    auto insert = makeOplogEntry(OpTypeEnum::kInsert,            // op type
                                 nss,                            // namespace
                                 BSON("_id" << 1 << "x" << 2),   // o
                                 testUuid(),                     // uuid
                                 boost::none,                    // fromMigrate
                                 BSON("x" << 2 << "_id" << 1));  // o2

    Document expectedInsert{
        {DSChangeStream::kIdField,
         makeResumeToken(
             kDefaultTs, testUuid(), BSON("x" << 2 << "_id" << 1), DSChangeStream::kInsertOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kInsertOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kFullDocumentField, D{{"_id", 1}, {"x", 2}}},
        {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
        {DSChangeStream::kDocumentKeyField, D{{"x", 2}, {"_id", 1}}},  // Note _id <-> x reversal.
    };
    checkTransformation(insert, expectedInsert);
    bool fromMigrate = false;  // also check actual "fromMigrate: false" not filtered
    auto insert2 = makeOplogEntry(insert.getOpType(),    // op type
                                  insert.getNss(),       // namespace
                                  insert.getObject(),    // o
                                  insert.getUuid(),      // uuid
                                  fromMigrate,           // fromMigrate
                                  insert.getObject2());  // o2
    checkTransformation(insert2, expectedInsert);
}

// The transform records the event it builds on the ExpressionContext, only for streams opted in to
// 'showErrorsAsEvents'.
class ChangeStreamTransformRecordsEventTest : public ChangeStreamStageTest {
protected:
    std::unique_ptr<exec::agg::Pipeline> makeInsertPipeline(bool showErrorsAsEvents) {
        auto insert = makeOplogEntry(OpTypeEnum::kInsert,           // op type
                                     nss,                           // namespace
                                     BSON("_id" << 1 << "x" << 2),  // o
                                     testUuid(),                    // uuid
                                     boost::none,                   // fromMigrate
                                     BSON("_id" << 1));             // o2
        // Baked into the spec (as production does) rather than set on the expCtx afterward, so the
        // flag is visible to the transform stage at construction time.
        BSONObj spec =
            BSON(DocumentSourceChangeStream::kStageName
                 << (showErrorsAsEvents ? BSON("showErrorsAsEvents"
                                               << true << "startAtOperationTime" << kDefaultTs)
                                        : BSON("startAtOperationTime" << kDefaultTs)));
        unittest::ServerParameterGuard flagEnabler("featureFlagChangeStreamEmitErrorEvents",
                                                   showErrorsAsEvents);
        auto pipeline = makeExecPipeline(insert, spec);
        return pipeline;
    }
};

TEST_F(ChangeStreamTransformRecordsEventTest, DoesNotRecordWhenOptionIsOff) {
    auto pipeline = makeInsertPipeline(false /* showErrorsAsEvents */);

    ASSERT_TRUE(pipeline->getStages().back()->getNext().isAdvanced());
    ASSERT_FALSE(getExpCtx()->getActiveChangeStreamEvent());
}

TEST_F(ChangeStreamTransformRecordsEventTest, RecordsBuiltEventWhenOptionIsOn) {
    auto pipeline = makeInsertPipeline(true /* showErrorsAsEvents */);

    auto next = pipeline->getStages().back()->getNext();
    ASSERT_TRUE(next.isAdvanced());

    const auto& recorded = getExpCtx()->getActiveChangeStreamEvent();
    ASSERT_TRUE(recorded);
    // The recorded state is the event-identity snapshot (not the full document): the fields needed
    // to rebuild an error event plus the resume-token sort key.
    const auto& live = next.getDocument();
    ASSERT_VALUE_EQ(recorded->getField(DSChangeStream::kIdField),
                    live.getField(DSChangeStream::kIdField));
    ASSERT_VALUE_EQ(recorded->getField(DSChangeStream::kClusterTimeField),
                    live.getField(DSChangeStream::kClusterTimeField));
    ASSERT_VALUE_EQ(recorded->getField(DSChangeStream::kWallTimeField),
                    live.getField(DSChangeStream::kWallTimeField));
    ASSERT_VALUE_EQ(recorded->getField(DSChangeStream::kNamespaceField),
                    live.getField(DSChangeStream::kNamespaceField));
    ASSERT_VALUE_EQ(recorded->getField(DSChangeStream::kDocumentKeyField),
                    live.getField(DSChangeStream::kDocumentKeyField));
    ASSERT_VALUE_EQ(recorded->metadata().getSortKey(), live.metadata().getSortKey());
}

// The transform records only the change events it produces; a pause-execution result is passed
// through without producing one, so nothing is recorded for it.
TEST_F(ChangeStreamTransformRecordsEventTest, PauseExecutionDoesNotRecord) {
    unittest::ServerParameterGuard flagEnabler("featureFlagChangeStreamEmitErrorEvents", true);

    auto mockSource = exec::agg::MockStage::createForTest(
        std::deque<exec::agg::GetNextResult>{exec::agg::GetNextResult::makePauseExecution()},
        getExpCtx());

    // Build the transform stage against a mock source so we can feed a pause-execution result.
    auto transformDS = DocumentSourceChangeStreamTransform::createFromBson(
        BSON(DocumentSourceChangeStreamTransform::kStageName
             << BSON("showErrorsAsEvents" << true << "startAtOperationTime" << kDefaultTs))
            .firstElement(),
        getExpCtx());
    auto transformStage = exec::agg::buildStageAndStitch(transformDS, mockSource);

    auto next = transformStage->getNext();
    ASSERT_TRUE(next.isPaused());
    // A pause does not produce a change event, so nothing is recorded.
    ASSERT_FALSE(getExpCtx()->getActiveChangeStreamEvent());
}

// The transform records only events it produces; EOF passes through without producing a change
// event, so nothing is recorded.
TEST_F(ChangeStreamTransformRecordsEventTest, EOFPassesThroughWithoutRecording) {
    unittest::ServerParameterGuard flagEnabler("featureFlagChangeStreamEmitErrorEvents", true);

    auto mockSource = exec::agg::MockStage::createForTest(
        std::deque<exec::agg::GetNextResult>{exec::agg::GetNextResult::makeEOF()}, getExpCtx());

    auto transformDS = DocumentSourceChangeStreamTransform::createFromBson(
        BSON(DocumentSourceChangeStreamTransform::kStageName
             << BSON("showErrorsAsEvents" << true << "startAtOperationTime" << kDefaultTs))
            .firstElement(),
        getExpCtx());
    auto transformStage = exec::agg::buildStageAndStitch(transformDS, mockSource);

    auto next = transformStage->getNext();
    ASSERT_TRUE(next.isEOF());
    ASSERT_FALSE(getExpCtx()->getActiveChangeStreamEvent());
}

// A control document passes through the transform; it must not be recorded as the in-flight event,
// since it is not an ordinary resumable change event.
TEST_F(ChangeStreamTransformRecordsEventTest, DoesNotRecordControlEvent) {
    unittest::ServerParameterGuard flagEnabler("featureFlagChangeStreamEmitErrorEvents", true);

    MutableDocument control;
    control[DSChangeStream::kOperationTypeField] = Value(DSChangeStream::kInvalidateOpType);
    control.metadata().setSortKey(Value(BSON("_data" << "token")), true /* isSingleElem */);
    control.metadata().setChangeStreamControlEvent(
        DocumentMetadataFields::ChangeStreamControlEventType::kTopology);

    auto mockSource = exec::agg::MockStage::createForTest(
        std::deque<exec::agg::GetNextResult>{
            exec::agg::GetNextResult::makeAdvancedControlDocument(control.freeze())},
        getExpCtx());

    auto transformDS = DocumentSourceChangeStreamTransform::createFromBson(
        BSON(DocumentSourceChangeStreamTransform::kStageName
             << BSON("showErrorsAsEvents" << true << "startAtOperationTime" << kDefaultTs))
            .firstElement(),
        getExpCtx());
    auto transformStage = exec::agg::buildStageAndStitch(transformDS, mockSource);

    auto next = transformStage->getNext();
    ASSERT_TRUE(next.isAdvancedControlDocument());
    ASSERT_FALSE(getExpCtx()->getActiveChangeStreamEvent());
}

// Verifies that a user $project, which strips fields from a change stream event, does not affect
// the event identity recorded by the transform. The recorded document is a refcounted, immutable
// snapshot taken before user stages run; projection builds a NEW downstream document and cannot
// mutate the already-recorded snapshot.
TEST_F(ChangeStreamTransformRecordsEventTest, RecordedEventIsUnaffectedByUpstreamProjection) {
    unittest::ServerParameterGuard flagEnabler("featureFlagChangeStreamEmitErrorEvents", true);

    // An event carrying fields that a user $project may strip (documentKey, ns, clusterTime), plus
    // the resume-token sort key that identifies it.
    MutableDocument event;
    event[DSChangeStream::kOperationTypeField] = Value(DSChangeStream::kInsertOpType);
    event[DSChangeStream::kDocumentKeyField] = Value(Document{{"_id"sv, 1}});
    event[DSChangeStream::kNamespaceField] = Value(Document{{"db"sv, "test"sv}, {"coll"sv, "c"sv}});
    event[DSChangeStream::kClusterTimeField] = Value(kDefaultTs);
    event.metadata().setSortKey(Value(BSON("_data" << "token")), true /* isSingleElem */);
    const Document recordedSnapshot = event.freeze();

    // Record the event identity, as the transform stage does before user stages run.
    change_stream::recordActiveEventIdentity(getExpCtx(), recordedSnapshot);
    ASSERT_TRUE(getExpCtx()->getActiveChangeStreamEvent());

    // A $project that removes exactly the fields above. It builds a new downstream document.
    auto mockSource = exec::agg::MockStage::createForTest(recordedSnapshot, getExpCtx());
    auto project = DocumentSourceProject::create(
        BSON("documentKey" << 0 << "ns" << 0 << "clusterTime" << 0), getExpCtx(), "$project"sv);
    auto projectStage = exec::agg::buildStageAndStitch(project, mockSource);

    auto next = projectStage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    // The projected (new) document no longer has the stripped fields...
    ASSERT_TRUE(next.getDocument()[DSChangeStream::kDocumentKeyField].missing());
    ASSERT_TRUE(next.getDocument()[DSChangeStream::kNamespaceField].missing());
    ASSERT_TRUE(next.getDocument()[DSChangeStream::kClusterTimeField].missing());

    // ...but the recorded snapshot still does: projection cannot mutate the recorded, immutable
    // document; it only produced a separate downstream document.
    const auto& active = getExpCtx()->getActiveChangeStreamEvent();
    ASSERT_TRUE(active);
    ASSERT_VALUE_EQ(active->getField(DSChangeStream::kDocumentKeyField),
                    recordedSnapshot.getField(DSChangeStream::kDocumentKeyField));
    ASSERT_VALUE_EQ(active->getField(DSChangeStream::kNamespaceField),
                    recordedSnapshot.getField(DSChangeStream::kNamespaceField));
    ASSERT_VALUE_EQ(active->getField(DSChangeStream::kClusterTimeField),
                    recordedSnapshot.getField(DSChangeStream::kClusterTimeField));
}

// A source that yields one insert change event's oplog entry, then fails on each subsequent call,
// modelling a change stream whose NEXT event (B) fails while it is being produced, after a previous
// event (A) was already delivered to -- or dropped by -- the stages above the transform.
class InsertThenFailSource final : public exec::agg::Stage {
public:
    InsertThenFailSource(const boost::intrusive_ptr<ExpressionContext>& expCtx, BSONObj insertOplog)
        : Stage("$insertThenFail", expCtx), _insertOplog(std::move(insertOplog)) {}

    exec::agg::GetNextResult doGetNext() final {
        if (!_delivered) {
            _delivered = true;
            return exec::agg::GetNextResult(Document(_insertOplog));
        }
        uasserted(ErrorCodes::TypeMismatch, "next change event failed to transform");
        MONGO_UNREACHABLE;
    }

private:
    BSONObj _insertOplog;
    bool _delivered = false;
};

// Regression test for a stale-identity bug (ProdSec finding on 04b): the transform records the
// identity of the event it produces AFTER applyTransformation succeeds, and never clears it when it
// is asked to produce the NEXT event. So if event A is delivered/dropped above the transform (e.g.
// a user $match filters it out) and the following event B fails during transformation, the stale A
// identity remains in the slot. The top-level conversion stage would then build an operationType:
// "error" event attributed to A instead of B, mislabelling the failure and skipping B.
TEST_F(ChangeStreamTransformRecordsEventTest, DoesNotLeaveStaleIdentityWhenNextEventFails) {
    unittest::ServerParameterGuard flagEnabler("featureFlagChangeStreamEmitErrorEvents", true);

    auto insert = makeOplogEntry(OpTypeEnum::kInsert,           // op type
                                 nss,                           // namespace
                                 BSON("_id" << 1 << "x" << 2),  // o
                                 testUuid(),                    // uuid
                                 boost::none,                   // fromMigrate
                                 BSON("_id" << 1));             // o2
    auto source = make_intrusive<InsertThenFailSource>(getExpCtx(), insert.getEntry().toBSON());

    auto transformDS = DocumentSourceChangeStreamTransform::createFromBson(
        BSON(DocumentSourceChangeStreamTransform::kStageName
             << BSON("showErrorsAsEvents" << true << "startAtOperationTime" << kDefaultTs))
            .firstElement(),
        getExpCtx());
    auto transformStage = exec::agg::buildStageAndStitch(transformDS, source);

    // The first event transforms successfully and its identity is recorded.
    ASSERT_TRUE(transformStage->getNext().isAdvanced());
    ASSERT_TRUE(getExpCtx()->getActiveChangeStreamEvent());

    // Producing the next event fails. The stale identity from event A must not survive, or the
    // top-level conversion stage would attribute event B's failure to A.
    ASSERT_THROWS(transformStage->getNext(), AssertionException);
    ASSERT_FALSE(getExpCtx()->getActiveChangeStreamEvent());
}

TEST_F(ChangeStreamStageTest, TransformInsertDocKeyIdAndX) {
    auto insert = makeOplogEntry(OpTypeEnum::kInsert,            // op type
                                 nss,                            // namespace
                                 BSON("x" << 2 << "_id" << 1),   // o
                                 testUuid(),                     // uuid
                                 boost::none,                    // fromMigrate
                                 BSON("_id" << 1 << "x" << 2));  // o2

    Document expectedInsert{
        {DSChangeStream::kIdField,
         makeResumeToken(
             kDefaultTs, testUuid(), BSON("_id" << 1 << "x" << 2), DSChangeStream::kInsertOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kInsertOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kFullDocumentField, D{{"x", 2}, {"_id", 1}}},
        {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
        {DSChangeStream::kDocumentKeyField, D{{"_id", 1}, {"x", 2}}},  // _id first
    };
    checkTransformation(insert, expectedInsert);
}

TEST_F(ChangeStreamStageTest, TransformInsertDocKeyJustId) {
    auto insert = makeOplogEntry(OpTypeEnum::kInsert,           // op type
                                 nss,                           // namespace
                                 BSON("_id" << 1 << "x" << 2),  // o
                                 testUuid(),                    // uuid
                                 boost::none,                   // fromMigrate
                                 BSON("_id" << 1));             // o2

    Document expectedInsert{
        {DSChangeStream::kIdField,
         makeResumeToken(kDefaultTs, testUuid(), BSON("_id" << 1), DSChangeStream::kInsertOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kInsertOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kFullDocumentField, D{{"_id", 1}, {"x", 2}}},
        {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
        {DSChangeStream::kDocumentKeyField, D{{"_id", 1}}},
    };
    checkTransformation(insert, expectedInsert);
}

TEST_F(ChangeStreamStageTest, TransformInsertFromMigrate) {
    bool fromMigrate = true;
    auto insert = makeOplogEntry(OpTypeEnum::kInsert,           // op type
                                 nss,                           // namespace
                                 BSON("_id" << 1 << "x" << 1),  // o
                                 boost::none,                   // uuid
                                 fromMigrate,                   // fromMigrate
                                 boost::none);                  // o2

    checkTransformation(insert, boost::none);
}

TEST_F(ChangeStreamStageTest, TransformInsertFromMigrateShowMigrations) {
    unittest::ServerParameterGuard emitFromMigrate("changeStreamsEmitFromMigrate", true);

    constexpr bool fromMigrate = true;
    auto insert = makeOplogEntry(OpTypeEnum::kInsert,            // op type
                                 nss,                            // namespace
                                 BSON("x" << 2 << "_id" << 1),   // o
                                 testUuid(),                     // uuid
                                 fromMigrate,                    // fromMigrate
                                 BSON("_id" << 1 << "x" << 2));  // o2

    auto spec = fromjson("{$changeStream: {showMigrationEvents: true}}");
    Document expectedInsert{
        {DSChangeStream::kIdField,
         makeResumeToken(
             kDefaultTs, testUuid(), BSON("_id" << 1 << "x" << 2), DSChangeStream::kInsertOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kInsertOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kFullDocumentField, D{{"x", 2}, {"_id", 1}}},
        {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
        {DSChangeStream::kDocumentKeyField, D{{"_id", 1}, {"x", 2}}},  // _id first
        {DSChangeStream::kFromMigrateField, true},
    };
    checkTransformation(insert, expectedInsert, spec);
}

TEST_F(ChangeStreamStageTest, TransformInsertFromMigrateShowMigrationsDontEmitFromMigrate) {
    unittest::ServerParameterGuard emitFromMigrate("changeStreamsEmitFromMigrate", false);

    constexpr bool fromMigrate = true;
    auto insert = makeOplogEntry(OpTypeEnum::kInsert,            // op type
                                 nss,                            // namespace
                                 BSON("x" << 2 << "_id" << 1),   // o
                                 testUuid(),                     // uuid
                                 fromMigrate,                    // fromMigrate
                                 BSON("_id" << 1 << "x" << 2));  // o2

    auto spec = fromjson("{$changeStream: {showMigrationEvents: true}}");
    Document expectedInsert{
        {DSChangeStream::kIdField,
         makeResumeToken(
             kDefaultTs, testUuid(), BSON("_id" << 1 << "x" << 2), DSChangeStream::kInsertOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kInsertOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kFullDocumentField, D{{"x", 2}, {"_id", 1}}},
        {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
        {DSChangeStream::kDocumentKeyField, D{{"_id", 1}, {"x", 2}}},  // _id first
    };
    checkTransformation(insert, expectedInsert, spec);
}

TEST_F(ChangeStreamStageTest, TransformUpdateFields) {
    BSONObj diff = BSON("u" << BSON("y" << 1));
    BSONObj o = BSON("diff" << diff << "$v" << 2);
    BSONObj o2 = BSON("_id" << 1 << "x" << 2);
    auto updateField = makeOplogEntry(OpTypeEnum::kUpdate,  // op type
                                      nss,                  // namespace
                                      o,                    // o
                                      testUuid(),           // uuid
                                      boost::none,          // fromMigrate
                                      o2);                  // o2

    const auto expectedUpdateField =
        makeExpectedUpdateEvent(kDefaultTs,
                                nss,
                                o2,
                                D{{"updatedFields", D{{"y", 1}}},
                                  {"removedFields", std::vector<V>()},
                                  {"truncatedArrays", std::vector<V>()}});

    checkTransformation(updateField, expectedUpdateField);
}

TEST_F(ChangeStreamStageTest, TransformUpdateFieldsShowExpandedEvents) {
    BSONObj diff = BSON("u" << BSON("y" << 1));
    BSONObj o = BSON("diff" << diff << "$v" << 2);
    BSONObj o2 = BSON("_id" << 1 << "x" << 2);
    auto updateField = makeOplogEntry(OpTypeEnum::kUpdate,  // op type
                                      nss,                  // namespace
                                      o,                    // o
                                      testUuid(),           // uuid
                                      boost::none,          // fromMigrate
                                      o2);                  // o2

    const auto expectedUpdateField =
        makeExpectedUpdateEvent(kDefaultTs,
                                nss,
                                o2,
                                D{{"updatedFields", D{{"y", 1}}},
                                  {"removedFields", std::vector<V>()},
                                  {"truncatedArrays", std::vector<V>()},
                                  {"disambiguatedPaths", D{}}},
                                true);
    checkTransformation(updateField, expectedUpdateField, kShowExpandedEventsSpec);
}

TEST_F(ChangeStreamStageTest, TransformSimpleDeltaOplogUpdatedFields) {
    BSONObj diff = BSON("u" << BSON("a" << 1 << "b"
                                        << "updated"));

    runUpdateV2OplogTest(diff,
                         D{{"updatedFields", D{{"a", 1}, {"b", "updated"sv}}},
                           {"removedFields", std::vector<V>{}},
                           {"truncatedArrays", std::vector<V>{}}});
}

TEST_F(ChangeStreamStageTest, TransformSimpleDeltaOplogInsertFields) {
    BSONObj diff = BSON("i" << BSON("a" << 1 << "b"
                                        << "updated"));

    runUpdateV2OplogTest(diff,
                         D{{"updatedFields", D{{"a", 1}, {"b", "updated"sv}}},
                           {"removedFields", std::vector<V>{}},
                           {"truncatedArrays", std::vector<V>{}}});
}

TEST_F(ChangeStreamStageTest, TransformSimpleDeltaOplogRemovedFields) {
    BSONObj diff = BSON("d" << BSON("a" << false << "b" << false));

    runUpdateV2OplogTest(diff,
                         D{{"updatedFields", D{}},
                           {"removedFields", std::vector<V>{V("a"sv), V("b"sv)}},
                           {"truncatedArrays", std::vector<V>{}}});
}

TEST_F(ChangeStreamStageTest, TransformComplexDeltaOplog) {
    BSONObj diff = fromjson(
        "{"
        "   d: { a: false, b: false },"
        "   u: { c: 1, d: \"updated\" },"
        "   i: { e: 2, f: 3 }"
        "}");

    runUpdateV2OplogTest(diff,
                         D{{"updatedFields", D{{"c", 1}, {"d", "updated"sv}, {"e", 2}, {"f", 3}}},
                           {"removedFields", std::vector<V>{V("a"sv), V("b"sv)}},
                           {"truncatedArrays", std::vector<V>{}}});
}

TEST_F(ChangeStreamStageTest, TransformDeltaOplogSubObjectDiff) {
    BSONObj diff = fromjson(
        "{"
        "   u: { c: 1, d: \"updated\" },"
        "   ssubObj: {"
        "           d: { a: false, b: false },"
        "           u: { c: 1, d: \"updated\" }"
        "   }"
        "}");

    runUpdateV2OplogTest(
        diff,
        D{{"updatedFields",
           D{{"c", 1}, {"d", "updated"sv}, {"subObj.c", 1}, {"subObj.d", "updated"sv}}},
          {"removedFields", std::vector<V>{V("subObj.a"sv), V("subObj.b"sv)}},
          {"truncatedArrays", std::vector<V>{}}});
}

TEST_F(ChangeStreamStageTest, TransformDeltaOplogSubArrayDiff) {
    BSONObj diff = fromjson(
        "{"
        "   sarrField: {a: true, l: 10,"
        "           u0: 1,"
        "           u1: {a: 1}},"
        "   sarrField2: {a: true, l: 20}"
        "}");

    runUpdateV2OplogTest(diff,
                         D{{"updatedFields", D{{"arrField.0", 1}, {"arrField.1", D{{"a", 1}}}}},
                           {"removedFields", std::vector<V>{}},
                           {"truncatedArrays",
                            std::vector<V>{V{D{{"field", "arrField"sv}, {"newSize", 10}}},
                                           V{D{{"field", "arrField2"sv}, {"newSize", 20}}}}}});
}

TEST_F(ChangeStreamStageTest, TransformDeltaOplogSubArrayDiffWithEmptyStringField) {
    BSONObj diff = fromjson(
        "{"
        "   s: {a: true, l: 10,"
        "           u0: 1,"
        "           u1: {a: 1}}"
        "}");

    runUpdateV2OplogTest(
        diff,
        D{{"updatedFields", D{{".0", 1}, {".1", D{{"a", 1}}}}},
          {"removedFields", std::vector<V>{}},
          {"truncatedArrays", std::vector<V>{V{D{{"field", ""sv}, {"newSize", 10}}}}}});
}

TEST_F(ChangeStreamStageTest, TransformDeltaOplogNestedComplexSubDiffs) {
    BSONObj diff = fromjson(
        "{"
        "   u: { a: 1, b: 2},"
        "   sarrField: {a: true, l: 10,"
        "           u0: 1,"
        "           u1: {a: 1},"
        "           s2: { u: {a: 1}},"  // "arrField.2.a" should be updated.
        "           u4: 1,"             // Test updating non-contiguous fields.
        "           u6: 2},"
        "   ssubObj: {"
        "           d: {b: false},"  // "subObj.b" should be removed.
        "           u: {a: 1}}"      // "subObj.a" should be updated.
        "}");

    runUpdateV2OplogTest(
        diff,
        D{{"updatedFields",
           D{
               {"a", 1},
               {"b", 2},
               {"arrField.0", 1},
               {"arrField.1", D{{"a", 1}}},
               {"arrField.2.a", 1},
               {"arrField.4", 1},
               {"arrField.6", 2},
               {"subObj.a", 1},
           }},
          {"removedFields", std::vector<V>{V("subObj.b"sv)}},
          {"truncatedArrays", std::vector<V>{V{D{{"field", "arrField"sv}, {"newSize", 10}}}}}});
}

// Legacy documents might not have an _id field; then the document key is the full (post-update)
// document.
TEST_F(ChangeStreamStageTest, TransformUpdateFieldsLegacyNoId) {
    BSONObj diff = BSON("u" << BSON("y" << 1));
    BSONObj o = BSON("diff" << diff << "$v" << 2);
    BSONObj o2 = BSON("x" << 1 << "y" << 1);
    auto updateField = makeOplogEntry(OpTypeEnum::kUpdate,  // op type
                                      nss,                  // namespace
                                      o,                    // o
                                      testUuid(),           // uuid
                                      boost::none,          // fromMigrate
                                      o2);                  // o2

    const auto expectedUpdateField =
        makeExpectedUpdateEvent(kDefaultTs,
                                nss,
                                o2,
                                D{{"updatedFields", D{{"y", 1}}},
                                  {"removedFields", std::vector<V>()},
                                  {"truncatedArrays", std::vector<V>()}});
    checkTransformation(updateField, expectedUpdateField);
}

TEST_F(ChangeStreamStageTest, TransformRemoveFields) {
    BSONObj diff = BSON("d" << BSON("y" << false));
    BSONObj o = BSON("diff" << diff << "$v" << 2);
    BSONObj o2 = BSON("_id" << 1 << "x" << 2);
    auto removeField = makeOplogEntry(OpTypeEnum::kUpdate,  // op type
                                      nss,                  // namespace
                                      o,                    // o
                                      testUuid(),           // uuid
                                      boost::none,          // fromMigrate
                                      o2);                  // o2

    const auto expectedUpdateField =
        makeExpectedUpdateEvent(kDefaultTs,
                                nss,
                                o2,
                                D{{"updatedFields", D{}},
                                  {"removedFields", {"y"sv}},
                                  {"truncatedArrays", std::vector<V>()}});
    checkTransformation(removeField, expectedUpdateField);
}  // namespace

TEST_F(ChangeStreamStageTest, TransformReplace) {
    BSONObj o = BSON("_id" << 1 << "x" << 2 << "y" << 1);
    BSONObj o2 = BSON("_id" << 1 << "x" << 2);
    auto replace = makeOplogEntry(OpTypeEnum::kUpdate,  // op type
                                  nss,                  // namespace
                                  o,                    // o
                                  testUuid(),           // uuid
                                  boost::none,          // fromMigrate
                                  o2);                  // o2

    // Replace
    Document expectedReplace{
        {DSChangeStream::kIdField,
         makeResumeToken(kDefaultTs, testUuid(), o2, DSChangeStream::kReplaceOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kReplaceOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kFullDocumentField, D{{"_id", 1}, {"x", 2}, {"y", 1}}},
        {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
        {DSChangeStream::kDocumentKeyField, D{{"_id", 1}, {"x", 2}}},
    };
    checkTransformation(replace, expectedReplace);
}

TEST_F(ChangeStreamStageTest, TransformReplaceShowExpandedEvents) {
    BSONObj o = BSON("_id" << 1 << "x" << 2 << "y" << 1);
    BSONObj o2 = BSON("_id" << 1 << "x" << 2);
    auto replace = makeOplogEntry(OpTypeEnum::kUpdate,  // op type
                                  nss,                  // namespace
                                  o,                    // o
                                  testUuid(),           // uuid
                                  boost::none,          // fromMigrate
                                  o2);                  // o2

    // Replace
    Document expectedReplace{
        {DSChangeStream::kIdField,
         makeResumeToken(kDefaultTs, testUuid(), o2, DSChangeStream::kReplaceOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kReplaceOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kCollectionUuidField, testUuid()},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kFullDocumentField, D{{"_id", 1}, {"x", 2}, {"y", 1}}},
        {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
        {DSChangeStream::kDocumentKeyField, D{{"_id", 1}, {"x", 2}}},
    };
    checkTransformation(replace, expectedReplace, kShowExpandedEventsSpec);
}

TEST_F(ChangeStreamStageTest, TransformDelete) {
    BSONObj o = BSON("_id" << 1 << "x" << 2);
    auto deleteEntry = makeOplogEntry(OpTypeEnum::kDelete,  // op type
                                      nss,                  // namespace
                                      o,                    // o
                                      testUuid(),           // uuid
                                      boost::none,          // fromMigrate
                                      boost::none);         // o2

    // Delete
    Document expectedDelete{
        {DSChangeStream::kIdField,
         makeResumeToken(kDefaultTs, testUuid(), o, DSChangeStream::kDeleteOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kDeleteOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
        {DSChangeStream::kDocumentKeyField, D{{"_id", 1}, {"x", 2}}},
    };
    checkTransformation(deleteEntry, expectedDelete);

    bool fromMigrate = false;  // also check actual "fromMigrate: false" not filtered
    auto deleteEntry2 = makeOplogEntry(deleteEntry.getOpType(),    // op type
                                       deleteEntry.getNss(),       // namespace
                                       deleteEntry.getObject(),    // o
                                       deleteEntry.getUuid(),      // uuid
                                       fromMigrate,                // fromMigrate
                                       deleteEntry.getObject2());  // o2

    checkTransformation(deleteEntry2, expectedDelete);
}

TEST_F(ChangeStreamStageTest, TransformDeleteShowExpandedEvents) {
    BSONObj o = BSON("_id" << 1 << "x" << 2);
    auto deleteEntry = makeOplogEntry(OpTypeEnum::kDelete,  // op type
                                      nss,                  // namespace
                                      o,                    // o
                                      testUuid(),           // uuid
                                      boost::none,          // fromMigrate
                                      boost::none);         // o2

    // Delete
    Document expectedDelete{
        {DSChangeStream::kIdField,
         makeResumeToken(kDefaultTs, testUuid(), o, DSChangeStream::kDeleteOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kDeleteOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kCollectionUuidField, testUuid()},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
        {DSChangeStream::kDocumentKeyField, D{{"_id", 1}, {"x", 2}}},
    };
    checkTransformation(deleteEntry, expectedDelete, kShowExpandedEventsSpec);

    bool fromMigrate = false;  // also check actual "fromMigrate: false" not filtered
    auto deleteEntry2 = makeOplogEntry(deleteEntry.getOpType(),    // op type
                                       deleteEntry.getNss(),       // namespace
                                       deleteEntry.getObject(),    // o
                                       deleteEntry.getUuid(),      // uuid
                                       fromMigrate,                // fromMigrate
                                       deleteEntry.getObject2());  // o2

    checkTransformation(deleteEntry2, expectedDelete, kShowExpandedEventsSpec);
}

TEST_F(ChangeStreamStageTest, TransformDeleteFromMigrate) {
    bool fromMigrate = true;
    auto deleteEntry = makeOplogEntry(OpTypeEnum::kDelete,  // op type
                                      nss,                  // namespace
                                      BSON("_id" << 1),     // o
                                      boost::none,          // uuid
                                      fromMigrate,          // fromMigrate
                                      boost::none);         // o2

    checkTransformation(deleteEntry, boost::none);
}

TEST_F(ChangeStreamStageTest, TransformDeleteFromMigrateShowMigrations) {
    unittest::ServerParameterGuard emitFromMigrate("changeStreamsEmitFromMigrate", true);

    constexpr bool fromMigrate = true;
    BSONObj o = BSON("_id" << 1);
    auto deleteEntry = makeOplogEntry(OpTypeEnum::kDelete,  // op type
                                      nss,                  // namespace
                                      o,                    // o
                                      testUuid(),           // uuid
                                      fromMigrate,          // fromMigrate
                                      BSON("_id" << 1));    // o2

    auto spec = fromjson("{$changeStream: {showMigrationEvents: true}}");
    Document expectedDelete{
        {DSChangeStream::kIdField,
         makeResumeToken(kDefaultTs, testUuid(), o, DSChangeStream::kDeleteOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kDeleteOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
        {DSChangeStream::kDocumentKeyField, D{{"_id", 1}}},
        {DSChangeStream::kFromMigrateField, true},
    };

    checkTransformation(deleteEntry, expectedDelete, spec);
}

TEST_F(ChangeStreamStageTest, TransformDeleteFromMigrateShowMigrationsDontEmitFromMigrate) {
    unittest::ServerParameterGuard emitFromMigrate("changeStreamsEmitFromMigrate", false);

    constexpr bool fromMigrate = true;
    BSONObj o = BSON("_id" << 1);
    auto deleteEntry = makeOplogEntry(OpTypeEnum::kDelete,  // op type
                                      nss,                  // namespace
                                      o,                    // o
                                      testUuid(),           // uuid
                                      fromMigrate,          // fromMigrate
                                      BSON("_id" << 1));    // o2

    auto spec = fromjson("{$changeStream: {showMigrationEvents: true}}");
    Document expectedDelete{
        {DSChangeStream::kIdField,
         makeResumeToken(kDefaultTs, testUuid(), o, DSChangeStream::kDeleteOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kDeleteOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
        {DSChangeStream::kDocumentKeyField, D{{"_id", 1}}},
    };

    checkTransformation(deleteEntry, expectedDelete, spec);
}

TEST_F(ChangeStreamStageTest, TransformDrop) {
    OplogEntry dropColl = createCommand(BSON("drop" << nss.coll()), testUuid());

    Document expectedDrop{
        {DSChangeStream::kIdField,
         makeResumeToken(kDefaultTs, testUuid(), Value(), DSChangeStream::kDropCollectionOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kDropCollectionOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
    };
    Document expectedInvalidate{
        {DSChangeStream::kIdField,
         makeResumeToken(kDefaultTs,
                         testUuid(),
                         Value(),
                         DSChangeStream::kDropCollectionOpType,
                         ResumeTokenData::FromInvalidate::kFromInvalidate)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kInvalidateOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kWallTimeField, Date_t()},
    };

    checkTransformation(dropColl, expectedDrop, kDefaultSpec, expectedInvalidate);
}

TEST_F(ChangeStreamStageTest, TransformDropShowExpandedEvents) {
    OplogEntry dropColl = createCommand(BSON("drop" << nss.coll()), testUuid());

    Document expectedDrop{
        {DSChangeStream::kIdField,
         makeResumeToken(kDefaultTs, testUuid(), Value(), DSChangeStream::kDropCollectionOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kDropCollectionOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kCollectionUuidField, testUuid()},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
    };

    Document expectedInvalidate{
        {DSChangeStream::kIdField,
         makeResumeToken(kDefaultTs,
                         testUuid(),
                         Value(),
                         DSChangeStream::kDropCollectionOpType,
                         ResumeTokenData::FromInvalidate::kFromInvalidate)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kInvalidateOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kWallTimeField, Date_t()},
    };

    checkTransformation(dropColl, expectedDrop, kShowExpandedEventsSpec, expectedInvalidate);
}

TEST_F(ChangeStreamStageTest, TransformCreate) {
    OplogEntry create = createCommand(BSON("create" << nss.coll() << "idIndex"
                                                    << BSON("v" << 2 << "key" << BSON("id" << 1))
                                                    << "name" << IndexConstants::kIdIndexName),
                                      testUuid());

    const auto expectedOpDescription = fromjson("{idIndex: {v: 2, key: {id: 1}}, name: '_id_'}");
    Document expectedCreate{
        {DSChangeStream::kIdField,
         makeResumeToken(
             kDefaultTs, testUuid(), expectedOpDescription, DSChangeStream::kCreateOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kCreateOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kCollectionUuidField, testUuid()},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
        {DSChangeStream::kOperationDescriptionField, Value(expectedOpDescription)},
        {DSChangeStream::kNsTypeField, "collection"sv}};

    checkTransformation(create, expectedCreate, kShowExpandedEventsSpec);
}

TEST_F(ChangeStreamStageTest, TransformRename) {
    NamespaceString otherColl = NamespaceString::createNamespaceString_forTest("test.bar");
    OplogEntry rename = createCommand(
        BSON("renameCollection" << nss.ns_forTest() << "to" << otherColl.ns_forTest()), testUuid());

    const auto opDesc =
        Value(D{{"to", D{{"db", otherColl.db_forTest()}, {"coll", otherColl.coll()}}}});
    Document expectedRename{
        {DSChangeStream::kRenameTargetNssField,
         D{{"db", otherColl.db_forTest()}, {"coll", otherColl.coll()}}},
        {DSChangeStream::kIdField,
         makeResumeToken(kDefaultTs, testUuid(), opDesc, DSChangeStream::kRenameCollectionOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kRenameCollectionOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
    };
    Document expectedInvalidate{
        {DSChangeStream::kIdField,
         makeResumeToken(kDefaultTs,
                         testUuid(),
                         opDesc,
                         DSChangeStream::kRenameCollectionOpType,
                         ResumeTokenData::FromInvalidate::kFromInvalidate)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kInvalidateOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kWallTimeField, Date_t()},
    };

    checkTransformation(rename, expectedRename, kDefaultSpec, expectedInvalidate);
}

TEST_F(ChangeStreamStageTest, TransformRenameShowExpandedEvents) {
    NamespaceString otherColl = NamespaceString::createNamespaceString_forTest("test.bar");
    auto dropTarget = UUID::gen();
    OplogEntry rename =
        createCommand(BSON("renameCollection" << nss.ns_forTest() << "to" << otherColl.ns_forTest()
                                              << "dropTarget" << dropTarget),
                      testUuid());

    const auto opDesc = V{
        D{{"to", D{{"db", otherColl.db_forTest()}, {"coll", otherColl.coll()}}},
          {"dropTarget", dropTarget}},
    };
    Document expectedRename{
        {DSChangeStream::kRenameTargetNssField,
         D{{"db", otherColl.db_forTest()}, {"coll", otherColl.coll()}}},
        {DSChangeStream::kIdField,
         makeResumeToken(kDefaultTs, testUuid(), opDesc, DSChangeStream::kRenameCollectionOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kRenameCollectionOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kCollectionUuidField, testUuid()},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
        {DSChangeStream::kOperationDescriptionField, opDesc},
    };
    Document expectedInvalidate{
        {DSChangeStream::kIdField,
         makeResumeToken(kDefaultTs,
                         testUuid(),
                         opDesc,
                         DSChangeStream::kRenameCollectionOpType,
                         ResumeTokenData::FromInvalidate::kFromInvalidate)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kInvalidateOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kWallTimeField, Date_t()},
    };

    checkTransformation(rename, expectedRename, kShowExpandedEventsSpec, expectedInvalidate);
}

TEST_F(ChangeStreamStageTest, TransformInvalidateFromMigrate) {
    NamespaceString otherColl = NamespaceString::createNamespaceString_forTest("test.bar");

    bool dropCollFromMigrate = true;
    OplogEntry dropColl =
        createCommand(BSON("drop" << nss.coll()), testUuid(), dropCollFromMigrate);
    bool dropDBFromMigrate = true;
    OplogEntry dropDB = createCommand(BSON("dropDatabase" << 1), boost::none, dropDBFromMigrate);
    bool renameFromMigrate = true;
    OplogEntry rename = createCommand(
        BSON("renameCollection" << nss.ns_forTest() << "to" << otherColl.ns_forTest()),
        boost::none,
        renameFromMigrate);

    for (auto& entry : {dropColl, dropDB, rename}) {
        checkTransformation(entry, boost::none);
    }
}

TEST_F(ChangeStreamStageTest, TransformRenameTarget) {
    NamespaceString otherColl = NamespaceString::createNamespaceString_forTest("test.bar");
    OplogEntry rename = createCommand(
        BSON("renameCollection" << otherColl.ns_forTest() << "to" << nss.ns_forTest()), testUuid());

    const auto opDesc = Value(D{{"to", D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}}});
    Document expectedRename{
        {DSChangeStream::kRenameTargetNssField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
        {DSChangeStream::kIdField,
         makeResumeToken(kDefaultTs, testUuid(), opDesc, DSChangeStream::kRenameCollectionOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kRenameCollectionOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kNamespaceField,
         D{{"db", otherColl.db_forTest()}, {"coll", otherColl.coll()}}},
    };
    Document expectedInvalidate{
        {DSChangeStream::kIdField,
         makeResumeToken(kDefaultTs,
                         testUuid(),
                         opDesc,
                         DSChangeStream::kRenameCollectionOpType,
                         ResumeTokenData::FromInvalidate::kFromInvalidate)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kInvalidateOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kWallTimeField, Date_t()},
    };

    checkTransformation(rename, expectedRename, kDefaultSpec, expectedInvalidate);
}

TEST_F(ChangeStreamStageTest, MatchFiltersDropDatabaseCommand) {
    OplogEntry dropDB = createCommand(BSON("dropDatabase" << 1), boost::none, false);
    checkTransformation(dropDB, boost::none);
}

TEST_F(ChangeStreamStageTest, TransformShardingEvents) {
    auto uuid = UUID::gen();

    for (auto eventType : {DSChangeStream::kShardCollectionOpType,
                           DSChangeStream::kMigrateLastChunkFromShardOpType,
                           DSChangeStream::kRefineCollectionShardKeyOpType,
                           DSChangeStream::kReshardCollectionOpType,
                           DSChangeStream::kReshardBeginOpType,
                           DSChangeStream::kReshardBlockingWritesOpType,
                           DSChangeStream::kReshardDoneCatchUpOpType}) {

        const bool hasReshardingUuid = eventType == DSChangeStream::kReshardBeginOpType ||
            eventType == DSChangeStream::kReshardBlockingWritesOpType ||
            eventType == DSChangeStream::kReshardDoneCatchUpOpType;

        BSONObjBuilder bob;
        bob.appendBool(eventType, 1);
        if (hasReshardingUuid) {
            bob.append(DSChangeStream::kReshardingUuidField, uuid.toBSON());
        }

        auto entry = makeOplogEntry(OpTypeEnum::kNoop,
                                    nss,
                                    BSONObj(),
                                    uuid,
                                    false,  // fromMigrate
                                    bob.obj());

        Value opDesc = V{D{}};
        if (hasReshardingUuid) {
            opDesc = V{D{{DSChangeStream::kReshardingUuidField, D{{"uuid"sv, uuid}}}}};
        }

        Document expectedDoc{
            {DSChangeStream::kReshardingUuidField,
             hasReshardingUuid ? V{D{{"uuid"sv, uuid}}} : V{}},
            {DSChangeStream::kIdField, makeResumeToken(kDefaultTs, uuid, opDesc, eventType)},
            {DSChangeStream::kOperationTypeField, eventType},
            {DSChangeStream::kClusterTimeField, kDefaultTs},
            {DSChangeStream::kCollectionUuidField, uuid},
            {DSChangeStream::kWallTimeField, Date_t()},
            {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
            {DSChangeStream::kOperationDescriptionField, opDesc},
        };

        // Using 'show...Events' here in order to see all relevant events.
        checkTransformation(
            entry,
            expectedDoc,
            BSON("$changeStream" << BSON("showSystemEvents" << true << "showExpandedEvents" << true
                                                            << "showMigrationEvents" << true)));
    }
}

TEST_F(ChangeStreamStageTest, TransformReshardBegin) {
    unittest::ServerParameterGuard emitFromMigrate("changeStreamsEmitFromMigrate", true);

    auto uuid = UUID::gen();
    auto reshardingUuid = UUID::gen();

    ReshardBeginChangeEventO2Field o2Field{nss, reshardingUuid};
    auto reshardingBegin = makeOplogEntry(OpTypeEnum::kNoop,
                                          nss,
                                          BSONObj(),
                                          uuid,
                                          true,  // fromMigrate
                                          o2Field.toBSON());

    auto spec = fromjson("{$changeStream: {showMigrationEvents: true, showExpandedEvents: true}}");

    const auto opDesc = V{D{{"reshardingUUID", reshardingUuid}}};
    Document expectedReshardingBegin{
        {DSChangeStream::kReshardingUuidField, reshardingUuid},
        {DSChangeStream::kIdField,
         makeResumeToken(kDefaultTs, uuid, opDesc, DSChangeStream::kReshardBeginOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kReshardBeginOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kCollectionUuidField, uuid},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
        {DSChangeStream::kOperationDescriptionField, opDesc},
        {DSChangeStream::kFromMigrateField, true},
    };
    checkTransformation(reshardingBegin, expectedReshardingBegin, spec);
}

TEST_F(ChangeStreamStageTest, TransformReshardBeginDontEmitFromMigrate) {
    unittest::ServerParameterGuard emitFromMigrate("changeStreamsEmitFromMigrate", false);

    auto uuid = UUID::gen();
    auto reshardingUuid = UUID::gen();

    ReshardBeginChangeEventO2Field o2Field{nss, reshardingUuid};
    auto reshardingBegin = makeOplogEntry(OpTypeEnum::kNoop,
                                          nss,
                                          BSONObj(),
                                          uuid,
                                          true,  // fromMigrate
                                          o2Field.toBSON());

    auto spec = fromjson("{$changeStream: {showMigrationEvents: true, showExpandedEvents: true}}");

    const auto opDesc = V{D{{"reshardingUUID", reshardingUuid}}};
    Document expectedReshardingBegin{
        {DSChangeStream::kReshardingUuidField, reshardingUuid},
        {DSChangeStream::kIdField,
         makeResumeToken(kDefaultTs, uuid, opDesc, DSChangeStream::kReshardBeginOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kReshardBeginOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kCollectionUuidField, uuid},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
        {DSChangeStream::kOperationDescriptionField, opDesc},
    };
    checkTransformation(reshardingBegin, expectedReshardingBegin, spec);
}

TEST_F(ChangeStreamStageTest, TransformReshardBlockingWrites) {
    auto uuid = UUID::gen();
    auto reshardingUuid = UUID::gen();

    ReshardBlockingWritesChangeEventO2Field o2Field{
        nss, reshardingUuid, std::string{resharding::kReshardFinalOpLogType}};
    auto reshardingBlockingWrites = makeOplogEntry(OpTypeEnum::kNoop,
                                                   nss,
                                                   BSONObj(),
                                                   uuid,
                                                   false,  // fromMigrate
                                                   o2Field.toBSON());

    auto spec = fromjson("{$changeStream: {showSystemEvents: true, showExpandedEvents: true}}");

    const auto opDesc =
        D{{"reshardingUUID", reshardingUuid}, {"type", resharding::kReshardFinalOpLogType}};

    Document expectedReshardingBlockingWrites{
        {DSChangeStream::kReshardingUuidField, reshardingUuid},
        {DSChangeStream::kIdField,
         makeResumeToken(kDefaultTs, uuid, opDesc, DSChangeStream::kReshardBlockingWritesOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kReshardBlockingWritesOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kCollectionUuidField, uuid},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
        {DSChangeStream::kOperationDescriptionField, opDesc},
    };
    checkTransformation(reshardingBlockingWrites, expectedReshardingBlockingWrites, spec);
}

TEST_F(ChangeStreamStageTest, TransformReshardDoneCatchUp) {
    unittest::ServerParameterGuard emitFromMigrate("changeStreamsEmitFromMigrate", true);

    auto existingUuid = UUID::gen();
    auto reshardingUuid = UUID::gen();
    auto temporaryNs = resharding::constructTemporaryReshardingNss(nss, existingUuid);

    ReshardDoneCatchUpChangeEventO2Field o2Field{temporaryNs, reshardingUuid};
    auto reshardDoneCatchUp = makeOplogEntry(OpTypeEnum::kNoop,
                                             temporaryNs,
                                             BSONObj(),
                                             reshardingUuid,
                                             true,  // fromMigrate
                                             o2Field.toBSON());

    auto spec = fromjson(
        "{$changeStream: {showMigrationEvents: true, allowToRunOnSystemNS: true, "
        "showExpandedEvents: true}}");
    auto expCtx = getExpCtx();
    expCtx->setNamespaceString(temporaryNs);

    const auto opDesc = V{D{{"reshardingUUID", reshardingUuid}}};
    Document expectedReshardingDoneCatchUp{
        {DSChangeStream::kReshardingUuidField, reshardingUuid},
        {DSChangeStream::kIdField,
         makeResumeToken(
             kDefaultTs, reshardingUuid, opDesc, DSChangeStream::kReshardDoneCatchUpOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kReshardDoneCatchUpOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kCollectionUuidField, reshardingUuid},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kNamespaceField,
         D{{"db", temporaryNs.db_forTest()}, {"coll", temporaryNs.coll()}}},
        {DSChangeStream::kOperationDescriptionField, opDesc},
        {DSChangeStream::kFromMigrateField, true},
    };

    checkTransformation(reshardDoneCatchUp, expectedReshardingDoneCatchUp, spec);
}

TEST_F(ChangeStreamStageTest, TransformReshardDoneCatchUpDontEmitFromMigrate) {
    unittest::ServerParameterGuard emitFromMigrate("changeStreamsEmitFromMigrate", false);

    auto existingUuid = UUID::gen();
    auto reshardingUuid = UUID::gen();
    auto temporaryNs = resharding::constructTemporaryReshardingNss(nss, existingUuid);

    ReshardDoneCatchUpChangeEventO2Field o2Field{temporaryNs, reshardingUuid};
    auto reshardDoneCatchUp = makeOplogEntry(OpTypeEnum::kNoop,
                                             temporaryNs,
                                             BSONObj(),
                                             reshardingUuid,
                                             true,  // fromMigrate
                                             o2Field.toBSON());

    auto spec = fromjson(
        "{$changeStream: {showMigrationEvents: true, allowToRunOnSystemNS: true, "
        "showExpandedEvents: true}}");
    auto expCtx = getExpCtx();
    expCtx->setNamespaceString(temporaryNs);

    const auto opDesc = V{D{{"reshardingUUID", reshardingUuid}}};
    Document expectedReshardingDoneCatchUp{
        {DSChangeStream::kReshardingUuidField, reshardingUuid},
        {DSChangeStream::kIdField,
         makeResumeToken(
             kDefaultTs, reshardingUuid, opDesc, DSChangeStream::kReshardDoneCatchUpOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kReshardDoneCatchUpOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kCollectionUuidField, reshardingUuid},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kNamespaceField,
         D{{"db", temporaryNs.db_forTest()}, {"coll", temporaryNs.coll()}}},
        {DSChangeStream::kOperationDescriptionField, opDesc},
    };

    checkTransformation(reshardDoneCatchUp, expectedReshardingDoneCatchUp, spec);
}

TEST_F(ChangeStreamStageTest, TransformEmptyApplyOps) {
    Document applyOpsDoc{{"applyOps", Value{std::vector<Document>{}}}};

    LogicalSessionFromClient lsid = testLsid();
    std::vector<Document> results = getApplyOpsResults(applyOpsDoc, lsid);

    // Should not return anything.
    ASSERT_EQ(results.size(), 0u);
}

DEATH_TEST_F(ChangeStreamStageTestDeathTest, ShouldCrashWithNoopInsideApplyOps, "Unexpected noop") {
    Document applyOpsDoc =
        Document{{"applyOps",
                  Value{std::vector<Document>{
                      Document{{"op", "n"sv},
                               {"ns", nss.ns_forTest()},
                               {"ui", testUuid()},
                               {"o", Value{Document{{"_id", 123}, {"x", "hallo"sv}}}}}}}}};
    LogicalSessionFromClient lsid = testLsid();
    getApplyOpsResults(applyOpsDoc, lsid);  // Should crash.
}

DEATH_TEST_F(ChangeStreamStageTestDeathTest,
             ShouldCrashWithEntryWithoutOpFieldInsideApplyOps,
             "Unexpected format for entry") {
    Document applyOpsDoc =
        Document{{"applyOps",
                  Value{std::vector<Document>{
                      Document{{"ns", nss.ns_forTest()},
                               {"ui", testUuid()},
                               {"o", Value{Document{{"_id", 123}, {"x", "hallo"sv}}}}}}}}};
    LogicalSessionFromClient lsid = testLsid();
    getApplyOpsResults(applyOpsDoc, lsid);  // Should crash.
}

DEATH_TEST_F(ChangeStreamStageTestDeathTest,
             ShouldCrashWithEntryWithNonStringOpFieldInsideApplyOps,
             "Unexpected format for entry") {
    Document applyOpsDoc =
        Document{{"applyOps",
                  Value{std::vector<Document>{
                      Document{{"op", 2},
                               {"ns", nss.ns_forTest()},
                               {"ui", testUuid()},
                               {"o", Value{Document{{"_id", 123}, {"x", "hallo"sv}}}}}}}}};
    LogicalSessionFromClient lsid = testLsid();
    getApplyOpsResults(applyOpsDoc, lsid);  // Should crash.
}

namespace {
Document makeSingleInsertApplyOps(const NamespaceString& nss, const UUID& uuid) {
    return Document{{"applyOps",
                     Value{std::vector<Document>{
                         Document{{"op", "i"sv},
                                  {"ns", nss.ns_forTest()},
                                  {"ui", uuid},
                                  {"o", Value{Document{{"_id", 123}, {"x", "hallo"sv}}}}}}}}};
}
}  // namespace

TEST_F(ChangeStreamStageTest, TransactionOpIndexBelowInt32MaxSucceeds) {
    // The last encodable index is INT32_MAX - 1.
    FailPointEnableBlock fp("changeStreamUnwindTransactionInitialTxnOpIndex",
                            BSON("index" << (static_cast<long long>(INT32_MAX) - 1)));
    auto results = getApplyOpsResults(makeSingleInsertApplyOps(nss, testUuid()), testLsid());
    ASSERT_EQ(results.size(), 1u);
}

TEST_F(ChangeStreamStageTest, TransactionOpIndexOfInt32MaxFailsWithFatalError) {
    FailPointEnableBlock fp("changeStreamUnwindTransactionInitialTxnOpIndex",
                            BSON("index" << static_cast<long long>(INT32_MAX)));
    ASSERT_THROWS_CODE(getApplyOpsResults(makeSingleInsertApplyOps(nss, testUuid()), testLsid()),
                       DBException,
                       ErrorCodes::ChangeStreamFatalError);
}

TEST_F(ChangeStreamStageTest, TransactionOpIndexAboveInt32MaxFailsWithFatalError) {
    FailPointEnableBlock fp("changeStreamUnwindTransactionInitialTxnOpIndex",
                            BSON("index" << (static_cast<long long>(INT32_MAX) + 5)));
    ASSERT_THROWS_CODE(getApplyOpsResults(makeSingleInsertApplyOps(nss, testUuid()), testLsid()),
                       DBException,
                       ErrorCodes::ChangeStreamFatalError);
}

TEST_F(ChangeStreamStageTest, TransactionOpIndexFailPointIgnoresNonTransactionApplyOps) {
    // Internal 'applyOps' entries that are not part of a transaction (no txnNumber) must not be
    // affected by the fail point, even when it would overflow the index for a real transaction.
    FailPointEnableBlock fp("changeStreamUnwindTransactionInitialTxnOpIndex",
                            BSON("index" << static_cast<long long>(INT32_MAX)));
    auto results = getApplyOpsResults(makeSingleInsertApplyOps(nss, testUuid()),
                                      testLsid(),
                                      kDefaultSpec,
                                      /*hasTxnNumber=*/false);
    ASSERT_EQ(results.size(), 1u);
}

TEST_F(ChangeStreamStageTest, TransformNonTxnNumberApplyOps) {
    Document applyOpsDoc =
        Document{{"applyOps",
                  Value{std::vector<Document>{
                      Document{{"op", "i"sv},
                               {"ns", nss.ns_forTest()},
                               {"ui", testUuid()},
                               {"o", Value{Document{{"_id", 123}, {"x", "hallo"sv}}}}}}}}};

    LogicalSessionFromClient lsid = testLsid();
    std::vector<Document> results =
        getApplyOpsResults(applyOpsDoc, lsid, kDefaultSpec, /*hasTxnNumber=*/false);

    ASSERT_EQ(results.size(), 1u);

    const auto nextDoc = results[0];
    ASSERT(nextDoc.getField("txnNumber").missing());
    ASSERT_EQ(nextDoc[DSChangeStream::kOperationTypeField].getString(),
              DSChangeStream::kInsertOpType);
    ASSERT_EQ(nextDoc[DSChangeStream::kFullDocumentField]["_id"].getInt(), 123);
    ASSERT_EQ(nextDoc[DSChangeStream::kFullDocumentField]["x"].getString(), "hallo");
    ASSERT_EQ(nextDoc["lsid"].getDocument().toBson().woCompare(lsid.toBSON()), 0);
}

TEST_F(ChangeStreamStageTest, TransformNonTxnNumberBatchedDeleteApplyOps) {

    Document applyOpsDoc{
        {"applyOps",
         Value{std::vector<Document>{
             Document{{"op", "d"sv},
                      {"ns", nss.ns_forTest()},
                      {"ui", testUuid()},
                      {"o", Value{Document{{"_id", 10}}}}},
             Document{{"op", "d"sv},
                      {"ns", nss.ns_forTest()},
                      {"ui", testUuid()},
                      {"o", Value{Document{{"_id", 11}}}}},
             Document{{"op", "d"sv},
                      {"ns", nss.ns_forTest()},
                      {"ui", testUuid()},
                      {"o", Value{Document{{"_id", 12}}}}},
         }}},
    };
    LogicalSessionFromClient lsid = testLsid();
    std::vector<Document> results =
        getApplyOpsResults(applyOpsDoc, lsid, kDefaultSpec, /*hasTxnNumber=*/false);

    ASSERT_EQ(results.size(), 3u);

    int i = 0;
    for (const auto& nextDoc : results) {
        ASSERT(nextDoc.getField("txnNumber").missing());
        ASSERT_EQ(nextDoc[DSChangeStream::kOperationTypeField].getString(),
                  DSChangeStream::kDeleteOpType);
        ASSERT_EQ(nextDoc[DSChangeStream::kDocumentKeyField]["_id"].getInt(), 10 + i++);
        ASSERT_EQ(nextDoc["lsid"].getDocument().toBson().woCompare(lsid.toBSON()), 0);
    }
}

TEST_F(ChangeStreamStageTest, TransformApplyOpsAppliedAtomicallyOmitsSessionInfo) {
    // A kApplyOpsAppliedAtomically applyOps is a retryable write, not a multi-document transaction.
    // Its inner operations are unwound into individual change events, but those events must not
    // carry session info (lsid/txnNumber) -- that is reserved for multi-document transactions so
    // clients can correlate their operations. Even though this oplog entry carries an lsid and
    // txnNumber, the unwind stage should not surface them on the events.
    Document applyOpsDoc{
        {"applyOps",
         Value{std::vector<Document>{
             Document{{"op", "i"sv},
                      {"ns", nss.ns_forTest()},
                      {"ui", testUuid()},
                      {"o", Value{Document{{"_id", 1}}}}},
             Document{{"op", "i"sv},
                      {"ns", nss.ns_forTest()},
                      {"ui", testUuid()},
                      {"o", Value{Document{{"_id", 2}}}}},
         }}},
    };
    LogicalSessionFromClient lsid = testLsid();
    std::vector<Document> results =
        getApplyOpsResults(applyOpsDoc,
                           lsid,
                           kDefaultSpec,
                           /*hasTxnNumber=*/true,
                           repl::MultiOplogEntryType::kApplyOpsAppliedAtomically);

    // Both inner operations are unwound into insert events.
    EXPECT_EQ(results.size(), 2u);

    int i = 1;
    for (const auto& nextDoc : results) {
        EXPECT_EQ(nextDoc[DSChangeStream::kOperationTypeField].getString(),
                  DSChangeStream::kInsertOpType);
        EXPECT_EQ(nextDoc[DSChangeStream::kFullDocumentField]["_id"].getInt(), i++);
        // Session info is not surfaced for a retryable-write applyOps.
        EXPECT_TRUE(nextDoc.getField("lsid").missing());
        EXPECT_TRUE(nextDoc.getField("txnNumber").missing());
    }
}

TEST_F(ChangeStreamStageTest, TransformApplyOpsAppliedAtomicallyDoesNotEmitEndOfTransaction) {
    // endOfTransaction events are emitted only for multi-document transactions. A
    // kApplyOpsAppliedAtomically applyOps is a retryable write, so even with the synthesis feature
    // flag, the server parameter, the opt-in and the marker all set (the conditions under which a
    // transaction would emit one) it must not produce an endOfTransaction event.
    unittest::ServerParameterGuard eotFlag("featureFlagEndOfTransactionChangeEventSynthesis", true);
    unittest::ServerParameterGuard eotParam("allowEndOfTransaction", true);

    const auto spec =
        BSON(DSChangeStream::kStageName << BSON("showEndOfTransaction" << "whenAvailable"));

    Document applyOpsDoc{
        {"applyOps",
         Value{std::vector<Document>{
             Document{{"op", "i"sv},
                      {"ns", nss.ns_forTest()},
                      {"ui", testUuid()},
                      {"o", Value{Document{{"_id", 1}}}}},
             Document{{"op", "i"sv},
                      {"ns", nss.ns_forTest()},
                      {"ui", testUuid()},
                      {"o", Value{Document{{"_id", 2}}}}},
         }}},
        {"allowEndOfTransaction", true},
    };
    LogicalSessionFromClient lsid = testLsid();
    std::vector<Document> results =
        getApplyOpsResults(applyOpsDoc,
                           lsid,
                           spec,
                           /*hasTxnNumber=*/true,
                           repl::MultiOplogEntryType::kApplyOpsAppliedAtomically);

    // Only the two inserts are emitted -- there is no trailing endOfTransaction event.
    EXPECT_EQ(results.size(), 2u);
    for (const auto& nextDoc : results) {
        EXPECT_EQ(nextDoc[DSChangeStream::kOperationTypeField].getString(),
                  DSChangeStream::kInsertOpType);
    }
}

TEST_F(ChangeStreamStageTest, TransformApplyOpsEndOfTransactionWithNewSynthesisPath) {
    // The 'featureFlagEndOfTransactionChangeEventSynthesis' path requires the
    // 'allowEndOfTransaction' server parameter, an explicit 'showEndOfTransaction' opt-in, and the
    // 'allowEndOfTransaction' marker on the final applyOps entry. It emits the event with the
    // reserved 'kEndOfTransactionTxnOpIndex'.
    unittest::ServerParameterGuard eotFlag("featureFlagEndOfTransactionChangeEventSynthesis", true);
    unittest::ServerParameterGuard eotParam("allowEndOfTransaction", true);
    unittest::ServerParameterGuard v2Flag("featureFlagChangeStreamReaderV2", true);
    unittest::ServerParameterGuard preciseShardTargeting(
        "featureFlagChangeStreamPreciseShardTargeting", true);
    ScopedChangeStreamReaderBuilderMock readerBuilder(
        std::make_unique<ChangeStreamReaderBuilderMock>());
    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;

    const auto spec =
        BSON(DSChangeStream::kStageName << BSON("showEndOfTransaction" << "whenAvailable"));

    Document applyOpsDoc{
        {"applyOps",
         Value{std::vector<Document>{
             Document{{"op", "i"sv},
                      {"ns", nss.ns_forTest()},
                      {"ui", testUuid()},
                      {"o", Value{Document{{"_id", 123}, {"x", "hallo"sv}}}}},
         }}},
        {"allowEndOfTransaction", true},
    };
    LogicalSessionFromClient lsid = testLsid();
    std::vector<Document> results = getApplyOpsResults(applyOpsDoc, lsid, spec);

    ASSERT_EQ(results.size(), 2u);
    ASSERT_EQ(results[0][DSChangeStream::kOperationTypeField].getString(),
              DSChangeStream::kInsertOpType);

    auto endOfTransaction = results[1];
    ASSERT_EQ(endOfTransaction[DSChangeStream::kOperationTypeField].getString(),
              DSChangeStream::kEndOfTransactionOpType);
    ASSERT_EQ(ResumeToken::parse(endOfTransaction["_id"].getDocument()).getData().txnOpIndex,
              kEndOfTransactionTxnOpIndex);
}

TEST_F(ChangeStreamStageTest,
       TransformApplyOpsEndOfTransactionNewSynthesisPathRespectsNamespacePredicate) {
    // The 'featureFlagEndOfTransactionChangeEventSynthesis' path applies the same
    // 'o2.endOfTransaction' namespace predicate as the legacy path, so a transaction that does not
    // touch the watched namespace yields no endOfTransaction event.
    unittest::ServerParameterGuard eotFlag("featureFlagEndOfTransactionChangeEventSynthesis", true);
    unittest::ServerParameterGuard eotParam("allowEndOfTransaction", true);

    const auto spec =
        BSON(DSChangeStream::kStageName << BSON("showEndOfTransaction" << "whenAvailable"));

    // The transaction touches a namespace other than the one the stream watches.
    Document applyOpsDoc{
        {"applyOps",
         Value{std::vector<Document>{
             Document{{"op", "i"sv},
                      {"ns", "someotherdb.collname"sv},
                      {"ui", testUuid()},
                      {"o", Value{Document{{"_id", 123}, {"x", "hallo"sv}}}}},
         }}},
        {"allowEndOfTransaction", true},
    };
    LogicalSessionFromClient lsid = testLsid();
    std::vector<Document> results = getApplyOpsResults(applyOpsDoc, lsid, spec);

    // Both the insert and the endOfTransaction event are filtered out by the stream's namespace.
    ASSERT_EQ(results.size(), 0u);
}

TEST_F(ChangeStreamStageTest, TransformApplyOpsEndOfTransactionNewSynthesisPathRequiresOptIn) {
    // With the 'featureFlagEndOfTransactionChangeEventSynthesis' feature flag, the server parameter
    // and the marker all set but no 'showEndOfTransaction' opt-in, no endOfTransaction event is
    // emitted.
    unittest::ServerParameterGuard eotFlag("featureFlagEndOfTransactionChangeEventSynthesis", true);
    unittest::ServerParameterGuard eotParam("allowEndOfTransaction", true);

    Document applyOpsDoc{
        {"applyOps",
         Value{std::vector<Document>{
             Document{{"op", "i"sv},
                      {"ns", nss.ns_forTest()},
                      {"ui", testUuid()},
                      {"o", Value{Document{{"_id", 123}, {"x", "hallo"sv}}}}},
         }}},
        {"allowEndOfTransaction", true},
    };
    LogicalSessionFromClient lsid = testLsid();
    std::vector<Document> results =
        getApplyOpsResults(applyOpsDoc, lsid, change_stream_test_helper::kDefaultSpec);

    ASSERT_EQ(results.size(), 1u);
    ASSERT_EQ(results[0][DSChangeStream::kOperationTypeField].getString(),
              DSChangeStream::kInsertOpType);
}

TEST_F(ChangeStreamStageTest, TransformApplyOpsEndOfTransactionNewSynthesisPathRequiresParameter) {
    // With the 'featureFlagEndOfTransactionChangeEventSynthesis' feature flag, the
    // 'showEndOfTransaction' opt-in and the marker set but the server parameter disabled, no
    // endOfTransaction event is emitted.
    unittest::ServerParameterGuard eotFlag("featureFlagEndOfTransactionChangeEventSynthesis", true);
    unittest::ServerParameterGuard eotParam("allowEndOfTransaction", false);
    unittest::ServerParameterGuard v2Flag("featureFlagChangeStreamReaderV2", true);
    unittest::ServerParameterGuard preciseShardTargeting(
        "featureFlagChangeStreamPreciseShardTargeting", true);
    ScopedChangeStreamReaderBuilderMock readerBuilder(
        std::make_unique<ChangeStreamReaderBuilderMock>());
    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;

    const auto spec =
        BSON(DSChangeStream::kStageName << BSON("showEndOfTransaction" << "whenAvailable"));

    Document applyOpsDoc{
        {"applyOps",
         Value{std::vector<Document>{
             Document{{"op", "i"sv},
                      {"ns", nss.ns_forTest()},
                      {"ui", testUuid()},
                      {"o", Value{Document{{"_id", 123}, {"x", "hallo"sv}}}}},
         }}},
        {"allowEndOfTransaction", true},
    };
    LogicalSessionFromClient lsid = testLsid();
    std::vector<Document> results = getApplyOpsResults(applyOpsDoc, lsid, spec);

    ASSERT_EQ(results.size(), 1u);
    ASSERT_EQ(results[0][DSChangeStream::kOperationTypeField].getString(),
              DSChangeStream::kInsertOpType);
}

TEST_F(ChangeStreamStageTest, TransformApplyOpsEndOfTransactionNewSynthesisPathRequiresMarker) {
    // With the 'featureFlagEndOfTransactionChangeEventSynthesis' feature flag, the server parameter
    // and the 'showEndOfTransaction' opt-in all set but the 'allowEndOfTransaction' marker missing
    // (the transaction committed while the kill switch was off), no endOfTransaction event is
    // emitted.
    unittest::ServerParameterGuard eotFlag("featureFlagEndOfTransactionChangeEventSynthesis", true);
    unittest::ServerParameterGuard eotParam("allowEndOfTransaction", true);
    unittest::ServerParameterGuard v2Flag("featureFlagChangeStreamReaderV2", true);
    unittest::ServerParameterGuard preciseShardTargeting(
        "featureFlagChangeStreamPreciseShardTargeting", true);
    ScopedChangeStreamReaderBuilderMock readerBuilder(
        std::make_unique<ChangeStreamReaderBuilderMock>());
    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;

    const auto spec =
        BSON(DSChangeStream::kStageName << BSON("showEndOfTransaction" << "whenAvailable"));

    Document applyOpsDoc{
        {"applyOps",
         Value{std::vector<Document>{
             Document{{"op", "i"sv},
                      {"ns", nss.ns_forTest()},
                      {"ui", testUuid()},
                      {"o", Value{Document{{"_id", 123}, {"x", "hallo"sv}}}}},
         }}},
    };
    LogicalSessionFromClient lsid = testLsid();
    std::vector<Document> results = getApplyOpsResults(applyOpsDoc, lsid, spec);

    ASSERT_EQ(results.size(), 1u);
    ASSERT_EQ(results[0][DSChangeStream::kOperationTypeField].getString(),
              DSChangeStream::kInsertOpType);
}

TEST_F(ChangeStreamStageTest, TransformApplyOpsEndOfTransactionRequiredPathFailsOnMissingMarker) {
    // A 'required' stream must fail when it reads a transaction that affects its watched namespace
    // but carries no 'allowEndOfTransaction' marker, i.e. a transaction that committed while the
    // kill switch was off. 'required' is enforced only on replica-set and router (mongos) streams;
    // a shard-local stream treats 'required' as 'whenAvailable' and never fails, which is covered
    // separately.
    unittest::ServerParameterGuard eotFlag("featureFlagEndOfTransactionChangeEventSynthesis", true);
    unittest::ServerParameterGuard eotParam("allowEndOfTransaction", true);

    const auto spec =
        BSON(DSChangeStream::kStageName << BSON("showEndOfTransaction" << "required"));

    Document applyOpsDoc{
        {"applyOps",
         Value{std::vector<Document>{
             Document{{"op", "i"sv},
                      {"ns", nss.ns_forTest()},
                      {"ui", testUuid()},
                      {"o", Value{Document{{"_id", 123}, {"x", "hallo"sv}}}}},
         }}},
    };
    LogicalSessionFromClient lsid = testLsid();
    ASSERT_THROWS_CODE(getApplyOpsResults(applyOpsDoc, lsid, spec),
                       DBException,
                       ErrorCodes::ChangeStreamFatalError);
}

TEST_F(ChangeStreamStageTest,
       TransformApplyOpsEndOfTransactionRequiredPathIgnoresUnwatchedNamespace) {
    // A 'required' stream must not fail for an ineligible transaction that does not touch its
    // watched namespace.
    unittest::ServerParameterGuard eotFlag("featureFlagEndOfTransactionChangeEventSynthesis", true);
    unittest::ServerParameterGuard eotParam("allowEndOfTransaction", true);

    const auto spec =
        BSON(DSChangeStream::kStageName << BSON("showEndOfTransaction" << "required"));

    Document applyOpsDoc{
        {"applyOps",
         Value{std::vector<Document>{
             Document{{"op", "i"sv},
                      {"ns", "someotherdb.collname"sv},
                      {"ui", testUuid()},
                      {"o", Value{Document{{"_id", 123}, {"x", "hallo"sv}}}}},
         }}},
    };
    LogicalSessionFromClient lsid = testLsid();
    std::vector<Document> results = getApplyOpsResults(applyOpsDoc, lsid, spec);

    ASSERT_EQ(results.size(), 0u);
}

TEST_F(ChangeStreamStageTest, TransformApplyOpsEndOfTransactionRequiredPathWithMarkerEmitsEvent) {
    // A 'required' stream emits the event normally for an eligible (marked) transaction.
    unittest::ServerParameterGuard eotFlag("featureFlagEndOfTransactionChangeEventSynthesis", true);
    unittest::ServerParameterGuard eotParam("allowEndOfTransaction", true);

    const auto spec =
        BSON(DSChangeStream::kStageName << BSON("showEndOfTransaction" << "required"));

    Document applyOpsDoc{
        {"applyOps",
         Value{std::vector<Document>{
             Document{{"op", "i"sv},
                      {"ns", nss.ns_forTest()},
                      {"ui", testUuid()},
                      {"o", Value{Document{{"_id", 123}, {"x", "hallo"sv}}}}},
         }}},
        {"allowEndOfTransaction", true},
    };
    LogicalSessionFromClient lsid = testLsid();
    std::vector<Document> results = getApplyOpsResults(applyOpsDoc, lsid, spec);

    ASSERT_EQ(results.size(), 2u);
    ASSERT_EQ(results[1][DSChangeStream::kOperationTypeField].getString(),
              DSChangeStream::kEndOfTransactionOpType);
}

TEST_F(ChangeStreamStageTest, ClassicOperationTypeFilterIncludesEndOfTransactionOnOptIn) {
    // A stream that opts in to endOfTransaction events must receive them even without
    // 'showExpandedEvents', so the classic operation type filter has to include 'endOfTransaction'.
    const auto containsEndOfTransaction = [](const BSONObj& filter) {
        for (const auto& opType : filter["operationType"]["$in"].Array()) {
            if (opType.String() == "endOfTransaction"sv) {
                return true;
            }
        }
        return false;
    };

    ASSERT_FALSE(
        containsEndOfTransaction(change_stream_filter::getMatchFilterForClassicOperationTypes(
            /*includeEndOfTransaction=*/false)));
    ASSERT_TRUE(
        containsEndOfTransaction(change_stream_filter::getMatchFilterForClassicOperationTypes(
            /*includeEndOfTransaction=*/true)));
}

TEST_F(ChangeStreamStageTest, CommitCommandEndOfTransactionMarkerOnObject2EmitsEvent) {
    // The 'allowEndOfTransaction' marker for a prepared (replica-set or single-shard) transaction
    // is carried on the commit entry's 'o2' rather than on its 'o', so that older binaries that
    // parse the commitTransaction 'o' strictly do not reject the entry. The unwind stage must read
    // the marker from 'o2' and synthesize the endOfTransaction event.
    unittest::ServerParameterGuard eotFlag("featureFlagEndOfTransactionChangeEventSynthesis", true);
    unittest::ServerParameterGuard eotParam("allowEndOfTransaction", true);
    unittest::ServerParameterGuard v2Flag("featureFlagChangeStreamReaderV2", true);
    unittest::ServerParameterGuard preciseShardTargeting(
        "featureFlagChangeStreamPreciseShardTargeting", true);
    ScopedChangeStreamReaderBuilderMock readerBuilder(
        std::make_unique<ChangeStreamReaderBuilderMock>());
    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;

    const auto spec =
        BSON(DSChangeStream::kStageName << BSON("showEndOfTransaction" << "whenAvailable"));

    // The transaction's operations live in a prepared applyOps entry.
    Document preparedApplyOps{
        {"applyOps",
         Value{std::vector<Document>{
             Document{{"op", "i"sv},
                      {"ns", nss.ns_forTest()},
                      {"ui", testUuid()},
                      {"o", Value{Document{{"_id", 123}, {"x", "hallo"sv}}}}}}}},
        {"prepare", true},
    };
    repl::OpTime applyOpsOpTime(Timestamp(99, 1), 1);
    auto preparedTransaction = makeOplogEntry(OpTypeEnum::kCommand,
                                              nss.getCommandNS(),
                                              preparedApplyOps.toBson(),
                                              testUuid(),
                                              boost::none,  // fromMigrate
                                              boost::none,  // o2
                                              applyOpsOpTime);

    // The commit entry carries the marker on 'o2' and links back to the prepared applyOps entry.
    OperationSessionInfo sessionInfo;
    sessionInfo.setTxnNumber(1);
    sessionInfo.setSessionId(makeLogicalSessionIdForTest());
    auto commitEntry = repl::DurableOplogEntry(
        kDefaultOpTime,                   // optime
        OpTypeEnum::kCommand,             // opType
        nss.getCommandNS(),               // namespace
        boost::none,                      // uuid
        boost::none,                      // fromMigrate
        boost::none,                      // checkExistenceForDiffInsert
        boost::none,                      // versionContext
        repl::OplogEntry::kOplogVersion,  // version
        BSON("commitTransaction" << 1 << "commitTimestamp" << kDefaultCommitTs),  // o
        BSON("allowEndOfTransaction" << true),                                    // o2
        sessionInfo,                                                              // sessionInfo
        boost::none,                                                              // upsert
        Date_t(),                                                                 // wall clock time
        {},                                                                       // statement ids
        applyOpsOpTime,  // optime of previous write within same transaction
        boost::none,     // pre-image optime
        boost::none,     // post-image optime
        boost::none,     // ShardId of resharding recipient
        boost::none,     // _id
        boost::none);    // needsRetryImage

    auto execPipeline = makeExecPipeline(commitEntry, spec);
    getExpCtx()->setMongoProcessInterface(std::make_unique<ChangeStreamMockMongoInterface>(
        std::vector<repl::OplogEntry>{preparedTransaction}));

    auto transform = execPipeline->getStages()[3].get();
    invariant(dynamic_cast<exec::agg::ChangeStreamTransformStage*>(transform) != nullptr);

    std::vector<Document> results;
    for (auto next = transform->getNext(); next.isAdvanced(); next = transform->getNext()) {
        results.push_back(next.releaseDocument());
    }

    // The transaction's insert is followed by the synthesized endOfTransaction event.
    ASSERT_EQ(results.size(), 2u);
    ASSERT_EQ(results[0][DSChangeStream::kOperationTypeField].getString(),
              DSChangeStream::kInsertOpType);
    ASSERT_EQ(results[1][DSChangeStream::kOperationTypeField].getString(),
              DSChangeStream::kEndOfTransactionOpType);
}

TEST_F(ChangeStreamStageTest, PreparedReplicaSetCommitEmitsCommitTimestamp) {
    // A prepared replica-set / single-shard transaction resolves to 'kEmitUserVisible', but its
    // commit entry still carries the transaction's commit timestamp, so the synthesized
    // endOfTransaction event must carry it when the stream was opened with 'showCommitTimestamp'.
    unittest::ServerParameterGuard eotFlag("featureFlagEndOfTransactionChangeEventSynthesis", true);
    unittest::ServerParameterGuard eotParam("allowEndOfTransaction", true);
    unittest::ServerParameterGuard v2Flag("featureFlagChangeStreamReaderV2", true);
    unittest::ServerParameterGuard preciseShardTargeting(
        "featureFlagChangeStreamPreciseShardTargeting", true);
    ScopedChangeStreamReaderBuilderMock readerBuilder(
        std::make_unique<ChangeStreamReaderBuilderMock>());
    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;

    getExpCtx()->setFromRouter(false);

    const auto spec = BSON(DSChangeStream::kStageName
                           << BSON("showEndOfTransaction" << "whenAvailable"
                                                          << "showCommitTimestamp" << true));

    repl::OpTime applyOpsOpTime(Timestamp(99, 1), 1);
    auto preparedTransaction = makePreparedApplyOpsEntry(nss, applyOpsOpTime);
    auto commitEntry = makePreparedReplicaSetCommitEntry(applyOpsOpTime);

    std::vector<GetNextResult> results =
        runShardPipeline(this, commitEntry, {preparedTransaction}, spec);

    // The transaction's insert is followed by the synthesized endOfTransaction event, which
    // carries the transaction's commit timestamp.
    ASSERT_EQ(results.size(), 2u);
    ASSERT_TRUE(results[0].isAdvanced());
    ASSERT_EQ(results[0].getDocument()[DSChangeStream::kOperationTypeField].getString(),
              DSChangeStream::kInsertOpType);
    ASSERT_TRUE(results[1].isAdvanced());
    const Document& endOfTransaction = results[1].getDocument();
    ASSERT_EQ(endOfTransaction[DSChangeStream::kOperationTypeField].getString(),
              DSChangeStream::kEndOfTransactionOpType);
    ASSERT_EQ(endOfTransaction[DSChangeStream::kCommitTimestampField].getTimestamp(),
              kDefaultCommitTs);
}

TEST_F(ChangeStreamStageTest, CoordinatedCommitEmitsAccountingControlEvent) {
    // A coordinated (multi-shard) transaction's commit entry carries the 'endOfTransactionScopes'
    // accounting metadata. When the stream opted in via 'showEndOfTransaction' and is router-bound,
    // the unwind stage emits an accounting control event (carrying the public 'endOfTransaction'
    // operation type) that the router's synthesis stage consumes.
    unittest::ServerParameterGuard eotFlag("featureFlagEndOfTransactionChangeEventSynthesis", true);
    unittest::ServerParameterGuard eotParam("allowEndOfTransaction", true);
    unittest::ServerParameterGuard v2Flag("featureFlagChangeStreamReaderV2", true);
    unittest::ServerParameterGuard preciseShardTargeting(
        "featureFlagChangeStreamPreciseShardTargeting", true);
    ScopedChangeStreamReaderBuilderMock readerBuilder(
        std::make_unique<ChangeStreamReaderBuilderMock>());
    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;

    getExpCtx()->setFromRouter(true);

    const auto spec =
        BSON(DSChangeStream::kStageName << BSON("showEndOfTransaction" << "whenAvailable"));

    repl::OpTime applyOpsOpTime(Timestamp(99, 1), 1);
    auto preparedTransaction = makePreparedApplyOpsEntry(nss, applyOpsOpTime);
    const BSONObj scopes =
        BSON("shardId" << "shardA"
                       << "collectionParticipants" << BSON(nss.ns_forTest() << BSON_ARRAY(0 << 1))
                       << "clusterParticipants" << BSON_ARRAY("shardA" << "shardB"));
    auto commitEntry = makeCoordinatedCommitEntry(scopes, applyOpsOpTime);

    std::vector<GetNextResult> results =
        runShardPipeline(this, commitEntry, {preparedTransaction}, spec);

    // The transaction's insert passes through as a regular change event, followed by the
    // accounting control event.
    ASSERT_EQ(results.size(), 2u);
    ASSERT_TRUE(results[0].isAdvanced());
    ASSERT_EQ(results[0].getDocument()[DSChangeStream::kOperationTypeField].getString(),
              DSChangeStream::kInsertOpType);

    ASSERT_TRUE(results[1].isAdvancedControlDocument());
    const Document& controlEvent = results[1].getDocument();
    ASSERT_TRUE(controlEvent.metadata().isChangeStreamControlEvent());
    ASSERT_EQ(controlEvent.metadata().getChangeStreamControlEventType(),
              DocumentMetadataFields::ChangeStreamControlEventType::kAccounting);
    ASSERT_EQ(controlEvent[DSChangeStream::kOperationTypeField].getString(),
              DSChangeStream::kEndOfTransactionOpType);
    ASSERT_EQ(controlEvent[DSChangeStream::kClusterTimeField].getTimestamp(), kDefaultTs);
    ASSERT_EQ(controlEvent[DSChangeStream::kCommitTimestampField].getTimestamp(), kDefaultCommitTs);
    ASSERT_BSONOBJ_EQ(controlEvent[kEndOfTransactionScopesField].getDocument().toBson(), scopes);

    // The control event's resume token uses the reserved sentinel index, so it sorts after every
    // operation of the transaction and is the token the router will assign to the emitted event.
    const auto token =
        ResumeToken::parse(controlEvent[DSChangeStream::kIdField].getDocument()).getData();
    ASSERT_EQ(token.txnOpIndex, kEndOfTransactionTxnOpIndex);
    ASSERT_EQ(token.clusterTime, kDefaultTs);
}

TEST_F(ChangeStreamStageTest, CoordinatedCommitRequiredStreamEmitsAccountingControlEvent) {
    // A 'required' stream must not fail on a coordinated transaction: its event is produced from
    // the accounting metadata by the router, so the shard emits the accounting control event
    // instead of treating the transaction as ineligible.
    unittest::ServerParameterGuard eotFlag("featureFlagEndOfTransactionChangeEventSynthesis", true);
    unittest::ServerParameterGuard eotParam("allowEndOfTransaction", true);
    unittest::ServerParameterGuard v2Flag("featureFlagChangeStreamReaderV2", true);
    unittest::ServerParameterGuard preciseShardTargeting(
        "featureFlagChangeStreamPreciseShardTargeting", true);
    ScopedChangeStreamReaderBuilderMock readerBuilder(
        std::make_unique<ChangeStreamReaderBuilderMock>());
    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;

    getExpCtx()->setFromRouter(true);

    const auto spec =
        BSON(DSChangeStream::kStageName << BSON("showEndOfTransaction" << "required"));

    repl::OpTime applyOpsOpTime(Timestamp(99, 1), 1);
    auto preparedTransaction = makePreparedApplyOpsEntry(nss, applyOpsOpTime);
    const BSONObj scopes =
        BSON("shardId" << "shardA"
                       << "collectionParticipants" << BSON(nss.ns_forTest() << BSON_ARRAY(0 << 1))
                       << "clusterParticipants" << BSON_ARRAY("shardA" << "shardB"));
    auto commitEntry = makeCoordinatedCommitEntry(scopes, applyOpsOpTime);

    std::vector<GetNextResult> results =
        runShardPipeline(this, commitEntry, {preparedTransaction}, spec);

    ASSERT_EQ(results.size(), 2u);
    ASSERT_TRUE(results[1].isAdvancedControlDocument());
    ASSERT_EQ(results[1].getDocument()[DSChangeStream::kOperationTypeField].getString(),
              DSChangeStream::kEndOfTransactionOpType);
}

TEST_F(ChangeStreamStageTest, CoordinatedCommitWithoutOptInEmitsNoAccountingControlEvent) {
    // Without a 'showEndOfTransaction' opt-in, a coordinated transaction's commit entry does not
    // produce an accounting control event.
    unittest::ServerParameterGuard eotFlag("featureFlagEndOfTransactionChangeEventSynthesis", true);
    unittest::ServerParameterGuard v2Flag("featureFlagChangeStreamReaderV2", true);
    unittest::ServerParameterGuard preciseShardTargeting(
        "featureFlagChangeStreamPreciseShardTargeting", true);
    ScopedChangeStreamReaderBuilderMock readerBuilder(
        std::make_unique<ChangeStreamReaderBuilderMock>());
    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;

    getExpCtx()->setFromRouter(true);

    repl::OpTime applyOpsOpTime(Timestamp(99, 1), 1);
    auto preparedTransaction = makePreparedApplyOpsEntry(nss, applyOpsOpTime);
    const BSONObj scopes =
        BSON("shardId" << "shardA"
                       << "collectionParticipants" << BSON(nss.ns_forTest() << BSON_ARRAY(0 << 1))
                       << "clusterParticipants" << BSON_ARRAY("shardA" << "shardB"));
    auto commitEntry = makeCoordinatedCommitEntry(scopes, applyOpsOpTime);

    std::vector<GetNextResult> results = runShardPipeline(
        this, commitEntry, {preparedTransaction}, change_stream_test_helper::kDefaultSpec);

    ASSERT_EQ(results.size(), 1u);
    ASSERT_TRUE(results[0].isAdvanced());
    ASSERT_EQ(results[0].getDocument()[DSChangeStream::kOperationTypeField].getString(),
              DSChangeStream::kInsertOpType);
}

TEST_F(ChangeStreamStageTest, CoordinatedCommitForUnwatchedScopeEmitsNoAccountingControlEvent) {
    // The accounting metadata does not reference the watched collection, so no accounting control
    // event is emitted (the transaction is irrelevant to this stream).
    unittest::ServerParameterGuard eotFlag("featureFlagEndOfTransactionChangeEventSynthesis", true);
    unittest::ServerParameterGuard v2Flag("featureFlagChangeStreamReaderV2", true);
    unittest::ServerParameterGuard preciseShardTargeting(
        "featureFlagChangeStreamPreciseShardTargeting", true);
    ScopedChangeStreamReaderBuilderMock readerBuilder(
        std::make_unique<ChangeStreamReaderBuilderMock>());
    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;

    getExpCtx()->setFromRouter(true);

    const auto spec =
        BSON(DSChangeStream::kStageName << BSON("showEndOfTransaction" << "whenAvailable"));

    repl::OpTime applyOpsOpTime(Timestamp(99, 1), 1);
    auto preparedTransaction = makePreparedApplyOpsEntry(nss, applyOpsOpTime);
    const BSONObj scopes = BSON(
        "shardId" << "shardA"
                  << "collectionParticipants" << BSON("someotherdb.collname" << BSON_ARRAY(0 << 1))
                  << "clusterParticipants" << BSON_ARRAY("shardA" << "shardB"));
    auto commitEntry = makeCoordinatedCommitEntry(scopes, applyOpsOpTime);

    std::vector<GetNextResult> results =
        runShardPipeline(this, commitEntry, {preparedTransaction}, spec);

    ASSERT_EQ(results.size(), 1u);
    ASSERT_TRUE(results[0].isAdvanced());
    ASSERT_EQ(results[0].getDocument()[DSChangeStream::kOperationTypeField].getString(),
              DSChangeStream::kInsertOpType);
}

TEST_F(ChangeStreamStageTest,
       CoordinatedCommitFromNonParticipantShardEmitsNoAccountingControlEvent) {
    // The accounting metadata references the watched collection, but only 'shardA' wrote it. This
    // record comes from 'shardB', which wrote only other collections, so it carries no information
    // for the router and is not emitted.
    unittest::ServerParameterGuard eotFlag("featureFlagEndOfTransactionChangeEventSynthesis", true);
    unittest::ServerParameterGuard v2Flag("featureFlagChangeStreamReaderV2", true);
    unittest::ServerParameterGuard preciseShardTargeting(
        "featureFlagChangeStreamPreciseShardTargeting", true);
    ScopedChangeStreamReaderBuilderMock readerBuilder(
        std::make_unique<ChangeStreamReaderBuilderMock>());
    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;

    getExpCtx()->setFromRouter(true);

    const auto spec =
        BSON(DSChangeStream::kStageName << BSON("showEndOfTransaction" << "whenAvailable"));

    repl::OpTime applyOpsOpTime(Timestamp(99, 1), 1);
    auto preparedTransaction = makePreparedApplyOpsEntry(nss, applyOpsOpTime);
    const BSONObj scopes = BSON(
        "shardId" << "shardB"
                  << "collectionParticipants"
                  << BSON(nss.ns_forTest() << BSON_ARRAY(0) << "otherdb.othercoll" << BSON_ARRAY(1))
                  << "clusterParticipants" << BSON_ARRAY("shardA" << "shardB"));
    auto commitEntry = makeCoordinatedCommitEntry(scopes, applyOpsOpTime);

    std::vector<GetNextResult> results =
        runShardPipeline(this, commitEntry, {preparedTransaction}, spec);

    ASSERT_EQ(results.size(), 1u);
    ASSERT_TRUE(results[0].isAdvanced());
    ASSERT_EQ(results[0].getDocument()[DSChangeStream::kOperationTypeField].getString(),
              DSChangeStream::kInsertOpType);
}

TEST_F(ChangeStreamStageTest, CoordinatedCommitForPassthroughEmitsUserVisibleEvent) {
    // A passthrough / direct-to-mongod stream runs entirely on the shard and has no router to
    // synthesize the event from an accounting control event, so the unwind stage emits the
    // user-visible endOfTransaction event directly. The transaction is cross-shard, so the event
    // carries the transaction's commit timestamp.
    unittest::ServerParameterGuard eotFlag("featureFlagEndOfTransactionChangeEventSynthesis", true);
    unittest::ServerParameterGuard eotParam("allowEndOfTransaction", true);
    unittest::ServerParameterGuard v2Flag("featureFlagChangeStreamReaderV2", true);
    unittest::ServerParameterGuard preciseShardTargeting(
        "featureFlagChangeStreamPreciseShardTargeting", true);
    ScopedChangeStreamReaderBuilderMock readerBuilder(
        std::make_unique<ChangeStreamReaderBuilderMock>());
    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;

    getExpCtx()->setFromRouter(false);

    const auto spec = BSON(DSChangeStream::kStageName
                           << BSON("showEndOfTransaction" << "whenAvailable"
                                                          << "showCommitTimestamp" << true));

    repl::OpTime applyOpsOpTime(Timestamp(99, 1), 1);
    auto preparedTransaction = makePreparedApplyOpsEntry(nss, applyOpsOpTime);
    const BSONObj scopes =
        BSON("shardId" << "shardA"
                       << "collectionParticipants" << BSON(nss.ns_forTest() << BSON_ARRAY(0 << 1))
                       << "clusterParticipants" << BSON_ARRAY("shardA" << "shardB"));
    auto commitEntry = makeCoordinatedCommitEntry(scopes, applyOpsOpTime);

    std::vector<GetNextResult> results =
        runShardPipeline(this, commitEntry, {preparedTransaction}, spec);

    // The transaction's insert passes through as a regular change event, followed by the
    // user-visible endOfTransaction event.
    ASSERT_EQ(results.size(), 2u);
    ASSERT_TRUE(results[0].isAdvanced());
    ASSERT_EQ(results[0].getDocument()[DSChangeStream::kOperationTypeField].getString(),
              DSChangeStream::kInsertOpType);

    ASSERT_TRUE(results[1].isAdvanced());
    const Document& endOfTransaction = results[1].getDocument();
    ASSERT_EQ(endOfTransaction[DSChangeStream::kOperationTypeField].getString(),
              DSChangeStream::kEndOfTransactionOpType);
    ASSERT_EQ(endOfTransaction[DSChangeStream::kClusterTimeField].getTimestamp(), kDefaultTs);
    // The stream was opened with 'showCommitTimestamp', so the cross-shard transaction's commit
    // timestamp is user-visible.
    ASSERT_EQ(endOfTransaction[DSChangeStream::kCommitTimestampField].getTimestamp(),
              kDefaultCommitTs);
    // The event uses the reserved sentinel index, so its token sorts after every operation.
    ASSERT_EQ(ResumeToken::parse(endOfTransaction[DSChangeStream::kIdField].getDocument())
                  .getData()
                  .txnOpIndex,
              kEndOfTransactionTxnOpIndex);
}

TEST_F(ChangeStreamStageTest, CoordinatedCommitForPassthroughHonorsShowCommitTimestamp) {
    // As above, but without 'showCommitTimestamp': the user-visible endOfTransaction event of a
    // cross-shard transaction must omit the 'commitTimestamp' field, mirroring regular change
    // events.
    unittest::ServerParameterGuard eotFlag("featureFlagEndOfTransactionChangeEventSynthesis", true);
    unittest::ServerParameterGuard eotParam("allowEndOfTransaction", true);
    unittest::ServerParameterGuard v2Flag("featureFlagChangeStreamReaderV2", true);
    unittest::ServerParameterGuard preciseShardTargeting(
        "featureFlagChangeStreamPreciseShardTargeting", true);
    ScopedChangeStreamReaderBuilderMock readerBuilder(
        std::make_unique<ChangeStreamReaderBuilderMock>());
    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;

    getExpCtx()->setFromRouter(false);

    const auto spec =
        BSON(DSChangeStream::kStageName << BSON("showEndOfTransaction" << "whenAvailable"));

    repl::OpTime applyOpsOpTime(Timestamp(99, 1), 1);
    auto preparedTransaction = makePreparedApplyOpsEntry(nss, applyOpsOpTime);
    const BSONObj scopes =
        BSON("shardId" << "shardA"
                       << "collectionParticipants" << BSON(nss.ns_forTest() << BSON_ARRAY(0 << 1))
                       << "clusterParticipants" << BSON_ARRAY("shardA" << "shardB"));
    auto commitEntry = makeCoordinatedCommitEntry(scopes, applyOpsOpTime);

    std::vector<GetNextResult> results =
        runShardPipeline(this, commitEntry, {preparedTransaction}, spec);

    ASSERT_EQ(results.size(), 2u);
    ASSERT_TRUE(results[1].isAdvanced());
    const Document& endOfTransaction = results[1].getDocument();
    ASSERT_EQ(endOfTransaction[DSChangeStream::kOperationTypeField].getString(),
              DSChangeStream::kEndOfTransactionOpType);
    ASSERT(endOfTransaction[DSChangeStream::kCommitTimestampField].missing());
}

TEST_F(ChangeStreamStageTest, CoordinatedCommitForPassthroughForUnwatchedScopeEmitsNoEvent) {
    // A shard-local stream applies the same namespace-based predicate as the unprepared path, so a
    // coordinated transaction that does not touch the watched namespace yields no event.
    unittest::ServerParameterGuard eotFlag("featureFlagEndOfTransactionChangeEventSynthesis", true);
    unittest::ServerParameterGuard v2Flag("featureFlagChangeStreamReaderV2", true);
    unittest::ServerParameterGuard preciseShardTargeting(
        "featureFlagChangeStreamPreciseShardTargeting", true);
    ScopedChangeStreamReaderBuilderMock readerBuilder(
        std::make_unique<ChangeStreamReaderBuilderMock>());
    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;

    getExpCtx()->setFromRouter(false);

    const auto spec =
        BSON(DSChangeStream::kStageName << BSON("showEndOfTransaction" << "whenAvailable"));

    // The transaction's only operation is on a namespace other than the watched one.
    repl::OpTime applyOpsOpTime(Timestamp(99, 1), 1);
    auto preparedTransaction = makePreparedApplyOpsEntry(
        NamespaceString::createNamespaceString_forTest("someotherdb.collname"), applyOpsOpTime);
    const BSONObj scopes =
        BSON("shardId" << "shardA"
                       << "collectionParticipants" << BSON(nss.ns_forTest() << BSON_ARRAY(0 << 1))
                       << "clusterParticipants" << BSON_ARRAY("shardA" << "shardB"));
    auto commitEntry = makeCoordinatedCommitEntry(scopes, applyOpsOpTime);

    std::vector<GetNextResult> results =
        runShardPipeline(this, commitEntry, {preparedTransaction}, spec);

    // Neither the insert nor the endOfTransaction event is emitted.
    ASSERT_EQ(results.size(), 0u);
}

TEST_F(ChangeStreamStageTest, CoordinatedCommitPassthroughKillSwitchOffEmitsNoEvent) {
    // With the 'allowEndOfTransaction' kill switch off, the resolved behavior is 'kNone', so no
    // endOfTransaction event may be produced at all. This matters for a passthrough / shard-local
    // stream: the namespace predicate that normally decides whether a coordinated transaction
    // touches the watched scope is not applied when no event can be synthesized, so emitting anyway
    // would leak an unrelated transaction's session id, transaction number, commit timestamp and
    // affected namespaces into the stream.
    unittest::ServerParameterGuard eotFlag("featureFlagEndOfTransactionChangeEventSynthesis", true);
    unittest::ServerParameterGuard eotParam("allowEndOfTransaction", false);
    unittest::ServerParameterGuard v2Flag("featureFlagChangeStreamReaderV2", true);
    unittest::ServerParameterGuard preciseShardTargeting(
        "featureFlagChangeStreamPreciseShardTargeting", true);
    ScopedChangeStreamReaderBuilderMock readerBuilder(
        std::make_unique<ChangeStreamReaderBuilderMock>());
    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;

    getExpCtx()->setFromRouter(false);
    getExpCtx()->setForPerShardCursor(true);

    const auto spec =
        BSON(DSChangeStream::kStageName << BSON("showEndOfTransaction" << "whenAvailable"));

    // The transaction only touches a collection other than the watched one.
    repl::OpTime applyOpsOpTime(Timestamp(99, 1), 1);
    auto preparedTransaction = makePreparedApplyOpsEntry(
        NamespaceString::createNamespaceString_forTest("someotherdb.collname"), applyOpsOpTime);
    const BSONObj scopes = BSON(
        "shardId" << "shardA"
                  << "collectionParticipants" << BSON("someotherdb.collname" << BSON_ARRAY(0 << 1))
                  << "clusterParticipants" << BSON_ARRAY("shardA" << "shardB"));
    auto commitEntry = makeCoordinatedCommitEntry(scopes, applyOpsOpTime);

    std::vector<GetNextResult> results =
        runShardPipeline(this, commitEntry, {preparedTransaction}, spec);

    // Neither the insert nor the endOfTransaction event is emitted.
    ASSERT_EQ(results.size(), 0u);
}

TEST_F(ChangeStreamStageTest, CoordinatedCommitRouterKillSwitchOffEmitsNoControlEvent) {
    // As above for a router-bound stream: with the kill switch off, the shard must not emit an
    // accounting control event, so the router never synthesizes a user-visible endOfTransaction
    // event.
    unittest::ServerParameterGuard eotFlag("featureFlagEndOfTransactionChangeEventSynthesis", true);
    unittest::ServerParameterGuard eotParam("allowEndOfTransaction", false);
    unittest::ServerParameterGuard v2Flag("featureFlagChangeStreamReaderV2", true);
    unittest::ServerParameterGuard preciseShardTargeting(
        "featureFlagChangeStreamPreciseShardTargeting", true);
    ScopedChangeStreamReaderBuilderMock readerBuilder(
        std::make_unique<ChangeStreamReaderBuilderMock>());
    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;

    getExpCtx()->setFromRouter(true);

    const auto spec =
        BSON(DSChangeStream::kStageName << BSON("showEndOfTransaction" << "whenAvailable"));

    repl::OpTime applyOpsOpTime(Timestamp(99, 1), 1);
    auto preparedTransaction = makePreparedApplyOpsEntry(nss, applyOpsOpTime);
    const BSONObj scopes =
        BSON("shardId" << "shardA"
                       << "collectionParticipants" << BSON(nss.ns_forTest() << BSON_ARRAY(0 << 1))
                       << "clusterParticipants" << BSON_ARRAY("shardA" << "shardB"));
    auto commitEntry = makeCoordinatedCommitEntry(scopes, applyOpsOpTime);

    std::vector<GetNextResult> results =
        runShardPipeline(this, commitEntry, {preparedTransaction}, spec);

    ASSERT_EQ(results.size(), 1u);
    ASSERT_TRUE(results[0].isAdvanced());
    ASSERT_EQ(results[0].getDocument()[DSChangeStream::kOperationTypeField].getString(),
              DSChangeStream::kInsertOpType);
}

TEST_F(ChangeStreamStageTest, ShardLocalRequiredStreamTreatsRequiredAsWhenAvailable) {
    // A shard-local stream (passthrough / direct-to-mongod) cannot count the other participants
    // of a multi-shard transaction, so it treats 'required' as 'whenAvailable': it must not fail
    // on an ineligible transaction that affects its watched namespace.
    unittest::ServerParameterGuard eotFlag("featureFlagEndOfTransactionChangeEventSynthesis", true);
    unittest::ServerParameterGuard eotParam("allowEndOfTransaction", true);
    getExpCtx()->setFromRouter(false);
    getExpCtx()->setForPerShardCursor(true);

    const auto spec =
        BSON(DSChangeStream::kStageName << BSON("showEndOfTransaction" << "required"));

    Document applyOpsDoc{
        {"applyOps",
         Value{std::vector<Document>{
             Document{{"op", "i"sv},
                      {"ns", nss.ns_forTest()},
                      {"ui", testUuid()},
                      {"o", Value{Document{{"_id", 123}, {"x", "hallo"sv}}}}}}}},
    };
    LogicalSessionFromClient lsid = testLsid();
    std::vector<Document> results = getApplyOpsResults(applyOpsDoc, lsid, spec);

    // The stream does not fail; it emits only the transaction's insert.
    ASSERT_EQ(results.size(), 1u);
    ASSERT_EQ(results[0][DSChangeStream::kOperationTypeField].getString(),
              DSChangeStream::kInsertOpType);
}

TEST_F(ChangeStreamStageTest, RouterForwardedRequiredStreamFailsOnIneligibleTransaction) {
    // A '$_passthroughToShard' cursor forwarded by a router is not shard-local: it has a
    // router-side merge that consumes the accounting control events, so 'required' is enforced and
    // the stream must fail on an ineligible transaction that affects its watched namespace.
    unittest::ServerParameterGuard eotFlag("featureFlagEndOfTransactionChangeEventSynthesis", true);
    unittest::ServerParameterGuard eotParam("allowEndOfTransaction", true);
    getExpCtx()->setFromRouter(true);
    getExpCtx()->setForPerShardCursor(true);

    const auto spec =
        BSON(DSChangeStream::kStageName << BSON("showEndOfTransaction" << "required"));

    Document applyOpsDoc{
        {"applyOps",
         Value{std::vector<Document>{
             Document{{"op", "i"sv},
                      {"ns", nss.ns_forTest()},
                      {"ui", testUuid()},
                      {"o", Value{Document{{"_id", 123}, {"x", "hallo"sv}}}}}}}},
    };
    LogicalSessionFromClient lsid = testLsid();
    ASSERT_THROWS_CODE(getApplyOpsResults(applyOpsDoc, lsid, spec),
                       DBException,
                       ErrorCodes::ChangeStreamFatalError);
}

TEST_F(ChangeStreamStageTest, TransformApplyOpsWithEntriesOnDifferentNs) {
    // Doesn't use the checkTransformation() pattern that other tests use since we expect multiple
    // documents to be returned from one applyOps.

    auto otherUUID = UUID::gen();
    Document applyOpsDoc{
        {"applyOps",
         Value{std::vector<Document>{
             Document{{"op", "i"sv},
                      {"ns", "someotherdb.collname"sv},
                      {"ui", otherUUID},
                      {"o", Value{Document{{"_id", 123}, {"x", "hallo"sv}}}}},
             Document{{"op", "u"sv},
                      {"ns", "someotherdb.collname"sv},
                      {"ui", otherUUID},
                      {"o", Value{Document{{"$set", Value{Document{{"x", "hallo 2"sv}}}}}}},
                      {"o2", Value{Document{{"_id", 123}}}}},
         }}},
    };
    LogicalSessionFromClient lsid = testLsid();
    std::vector<Document> results = getApplyOpsResults(applyOpsDoc, lsid);

    // All documents should be skipped.
    ASSERT_EQ(results.size(), 0u);
}

TEST_F(ChangeStreamStageTest, PreparedTransactionApplyOpsEntriesAreIgnored) {
    Document applyOpsDoc = Document{{"applyOps",
                                     Value{std::vector<Document>{Document{
                                         {"op", "i"sv},
                                         {"ns", nss.ns_forTest()},
                                         {"ui", testUuid()},
                                         {"o", Value{Document{{"_id", 123}, {"x", "hallo"sv}}}}}}}},
                                    {"prepare", true}};
    LogicalSessionFromClient lsid = testLsid();
    std::vector<Document> results = getApplyOpsResults(applyOpsDoc, lsid);

    // applyOps entries that are part of a prepared transaction are ignored. These entries will be
    // fetched for changeStreams delivery as part of transaction commit.
    ASSERT_EQ(results.size(), 0u);
}

TEST_F(ChangeStreamStageTest, CommitCommandReturnsOperationsFromPreparedTransaction) {
    // Create an oplog entry representing a prepared transaction.
    Document preparedApplyOps{
        {"applyOps",
         Value{std::vector<Document>{
             D{{"op", "i"sv},
               {"ns", nss.ns_forTest()},
               {"ui", testUuid()},
               {"o", V{D{{"_id", 123}}}},
               {"o2", V{D{}}}},
         }}},
        {"prepare", true},
    };

    repl::OpTime applyOpsOpTime(Timestamp(99, 1), 1);
    auto preparedTransaction = makeOplogEntry(OpTypeEnum::kCommand,
                                              nss.getCommandNS(),
                                              preparedApplyOps.toBson(),
                                              testUuid(),
                                              boost::none,  // fromMigrate
                                              boost::none,  // o2 field
                                              applyOpsOpTime);

    // Create an oplog entry representing the commit for the prepared transaction. The commit has a
    // 'prevWriteOpTimeInTransaction' value that matches the 'preparedApplyOps' entry, which the
    // ChangeStreamMockMongoInterface will pretend is in the oplog.
    OperationSessionInfo sessionInfo;
    sessionInfo.setTxnNumber(1);
    sessionInfo.setSessionId(makeLogicalSessionIdForTest());
    auto oplogEntry = repl::DurableOplogEntry(
        kDefaultOpTime,                   // optime
        OpTypeEnum::kCommand,             // opType
        nss.getCommandNS(),               // namespace
        boost::none,                      // uuid
        boost::none,                      // fromMigrate
        boost::none,                      // checkExistenceForDiffInsert
        boost::none,                      // versionContext
        repl::OplogEntry::kOplogVersion,  // version
        BSON("commitTransaction" << 1 << "commitTimestamp" << kDefaultCommitTs),  // o
        boost::none,                                                              // o2
        sessionInfo,                                                              // sessionInfo
        boost::none,                                                              // upsert
        Date_t(),                                                                 // wall clock time
        {},                                                                       // statement ids
        applyOpsOpTime,  // optime of previous write within same transaction
        boost::none,     // pre-image optime
        boost::none,     // post-image optime
        boost::none,     // ShardId of resharding recipient
        boost::none,     // _id
        boost::none);    // needsRetryImage

    {
        // No expanded events.

        // When the DocumentSourceChangeStreamTransform sees the "commitTransaction" oplog entry, we
        // expect it to return the insert op within our 'preparedApplyOps' oplog entry.
        Document expectedResult{
            {DSChangeStream::kTxnNumberField, static_cast<int>(*sessionInfo.getTxnNumber())},
            {DSChangeStream::kLsidField, Document{{sessionInfo.getSessionId()->toBSON()}}},
            {DSChangeStream::kIdField,
             makeResumeToken(kDefaultTs, testUuid(), BSONObj(), DSChangeStream::kInsertOpType)},
            {DSChangeStream::kOperationTypeField, DSChangeStream::kInsertOpType},
            {DSChangeStream::kClusterTimeField, kDefaultTs},
            {DSChangeStream::kWallTimeField, Date_t()},
            {DSChangeStream::kFullDocumentField, D{{"_id", 123}}},
            {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
            {DSChangeStream::kDocumentKeyField, D{}},
        };

        checkTransformation(oplogEntry, expectedResult, kDefaultSpec, {}, {preparedTransaction});
    }

    {
        // Expanded events: this will additionally emit the 'commitTimestamp' and 'collectionUUID'
        // fields.

        // When the DocumentSourceChangeStreamTransform sees the "commitTransaction" oplog entry, we
        // expect it to return the insert op within our 'preparedApplyOps' oplog entry.
        Document expectedResult{
            {DSChangeStream::kTxnNumberField, static_cast<int>(*sessionInfo.getTxnNumber())},
            {DSChangeStream::kLsidField, Document{{sessionInfo.getSessionId()->toBSON()}}},
            {DSChangeStream::kIdField,
             makeResumeToken(kDefaultTs, testUuid(), BSONObj(), DSChangeStream::kInsertOpType)},
            {DSChangeStream::kOperationTypeField, DSChangeStream::kInsertOpType},
            {DSChangeStream::kClusterTimeField, kDefaultTs},
            {DSChangeStream::kCommitTimestampField, kDefaultCommitTs},
            {DSChangeStream::kWallTimeField, Date_t()},
            {DSChangeStream::kFullDocumentField, D{{"_id", 123}}},
            {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
            {DSChangeStream::kDocumentKeyField, D{}},
        };

        checkTransformation(
            oplogEntry, expectedResult, kShowCommitTimestampSpec, {}, {preparedTransaction});
    }
}

TEST_F(ChangeStreamStageTest, TransactionWithMultipleOplogEntries) {
    OperationSessionInfo sessionInfo;
    sessionInfo.setTxnNumber(1);
    sessionInfo.setSessionId(makeLogicalSessionIdForTest());

    // Create two applyOps entries that together represent a whole transaction.
    repl::OpTime applyOpsOpTime1(Timestamp(100, 1), 1);
    Document applyOps1{
        {"applyOps",
         V{std::vector<Document>{
             D{{"op", "i"sv},
               {"ns", nss.ns_forTest()},
               {"ui", testUuid()},
               {"o", V{Document{{"_id", 123}}}},
               {"o2", V{Document{{"_id", 123}}}}},
             D{{"op", "i"sv},
               {"ns", nss.ns_forTest()},
               {"ui", testUuid()},
               {"o", V{Document{{"_id", 456}}}},
               {"o2", V{Document{{"_id", 456}}}}},
         }}},
        {"partialTxn", true},
    };

    auto transactionEntry1 = makeOplogEntry(OpTypeEnum::kCommand,
                                            nss.getCommandNS(),
                                            applyOps1.toBson(),
                                            testUuid(),
                                            boost::none,  // fromMigrate
                                            boost::none,  // o2 field
                                            applyOpsOpTime1,
                                            sessionInfo,
                                            repl::OpTime());

    repl::OpTime applyOpsOpTime2(Timestamp(100, 2), 1);
    Document applyOps2{
        {"applyOps",
         V{std::vector<Document>{
             D{{"op", "i"sv},
               {"ns", nss.ns_forTest()},
               {"ui", testUuid()},
               {"o", V{D{{"_id", 789}}}},
               {"o2", V{D{{"_id", 789}}}}},
         }}},
        /* The absence of the "partialTxn" and "prepare" fields indicates that this command commits
           the transaction. */
    };

    auto transactionEntry2 = makeOplogEntry(OpTypeEnum::kCommand,
                                            nss.getCommandNS(),
                                            applyOps2.toBson(),
                                            testUuid(),
                                            boost::none,  // fromMigrate
                                            boost::none,  // o2 field
                                            applyOpsOpTime2,
                                            sessionInfo,
                                            applyOpsOpTime1);

    // We do not use the checkTransformation() pattern that other tests use since we expect
    // multiple documents to be returned from one applyOps.
    auto execPipeline = makeExecPipeline(transactionEntry2, kDefaultSpec);
    auto transform = execPipeline->getStages()[3].get();
    invariant(dynamic_cast<exec::agg::ChangeStreamTransformStage*>(transform) != nullptr);

    // Populate the MockTransactionHistoryEditor in reverse chronological order.
    getExpCtx()->setMongoProcessInterface(std::make_unique<ChangeStreamMockMongoInterface>(
        std::vector<repl::OplogEntry>{transactionEntry2, transactionEntry1}));

    // We should get three documents from the change stream, based on the documents in the two
    // applyOps entries.
    auto next = transform->getNext();
    ASSERT(next.isAdvanced());
    auto nextDoc = next.releaseDocument();
    ASSERT_EQ(nextDoc[DSChangeStream::kTxnNumberField].getLong(), *sessionInfo.getTxnNumber());
    ASSERT_EQ(nextDoc[DSChangeStream::kOperationTypeField].getString(),
              DSChangeStream::kInsertOpType);
    ASSERT_EQ(nextDoc[DSChangeStream::kFullDocumentField]["_id"].getInt(), 123);
    // Note that we never expect to see a 'commitTimestamp' event field because the events are
    // not from a prepared transaction.
    assertCommitTimestamp(/*showCommitTimestamp=*/false, nextDoc);
    ASSERT_EQ(
        nextDoc["lsid"].getDocument().toBson().woCompare(sessionInfo.getSessionId()->toBSON()), 0);
    auto resumeToken = ResumeToken::parse(nextDoc["_id"].getDocument()).toDocument();
    ASSERT_DOCUMENT_EQ(resumeToken,
                       makeResumeToken(applyOpsOpTime2.getTimestamp(),
                                       testUuid(),
                                       V{D{{"_id", 123}}},
                                       DSChangeStream::kInsertOpType,
                                       ResumeTokenData::FromInvalidate::kNotFromInvalidate,
                                       0));

    next = transform->getNext();
    ASSERT(next.isAdvanced());
    nextDoc = next.releaseDocument();
    ASSERT_EQ(nextDoc[DSChangeStream::kTxnNumberField].getLong(), *sessionInfo.getTxnNumber());
    ASSERT_EQ(nextDoc[DSChangeStream::kOperationTypeField].getString(),
              DSChangeStream::kInsertOpType);
    ASSERT_EQ(nextDoc[DSChangeStream::kFullDocumentField]["_id"].getInt(), 456);
    // Note that we never expect to see a 'commitTimestamp' event field because the events are
    // not from a prepared transaction.
    assertCommitTimestamp(/*showCommitTimestamp=*/false, nextDoc);
    ASSERT_EQ(
        nextDoc["lsid"].getDocument().toBson().woCompare(sessionInfo.getSessionId()->toBSON()), 0);
    resumeToken = ResumeToken::parse(nextDoc["_id"].getDocument()).toDocument();
    ASSERT_DOCUMENT_EQ(resumeToken,
                       makeResumeToken(applyOpsOpTime2.getTimestamp(),
                                       testUuid(),
                                       V{D{{"_id", 456}}},
                                       DSChangeStream::kInsertOpType,
                                       ResumeTokenData::FromInvalidate::kNotFromInvalidate,
                                       1));

    next = transform->getNext();
    ASSERT(next.isAdvanced());
    nextDoc = next.releaseDocument();
    ASSERT_EQ(nextDoc[DSChangeStream::kTxnNumberField].getLong(), *sessionInfo.getTxnNumber());
    ASSERT_EQ(nextDoc[DSChangeStream::kOperationTypeField].getString(),
              DSChangeStream::kInsertOpType);
    ASSERT_EQ(nextDoc[DSChangeStream::kFullDocumentField]["_id"].getInt(), 789);
    // Note that we never expect to see a 'commitTimestamp' event field because the events are
    // not from a prepared transaction.
    assertCommitTimestamp(/*showCommitTimestamp=*/false, nextDoc);
    ASSERT_EQ(
        nextDoc["lsid"].getDocument().toBson().woCompare(sessionInfo.getSessionId()->toBSON()), 0);
    resumeToken = ResumeToken::parse(nextDoc["_id"].getDocument()).toDocument();
    ASSERT_DOCUMENT_EQ(resumeToken,
                       makeResumeToken(applyOpsOpTime2.getTimestamp(),
                                       testUuid(),
                                       V{D{{"_id", 789}}},
                                       DSChangeStream::kInsertOpType,
                                       ResumeTokenData::FromInvalidate::kNotFromInvalidate,
                                       2));
}

// Builds one entry of a kApplyOpsAppliedAtomically batch: an applyOps wrapping a single insert of
// 'insertId', tagged with the atomic multiOpType. 'partialTxn' and 'count' are set when provided,
// which is how a multi-entry batch's non-terminal and terminal entries are distinguished.
repl::OplogEntry makeAtomicBatchEntry(const OperationSessionInfo& sessionInfo,
                                      repl::OpTime opTime,
                                      repl::OpTime prevOpTime,
                                      int insertId,
                                      bool partialTxn = false,
                                      boost::optional<int> count = boost::none) {
    BSONObjBuilder oField;
    oField.append(
        "applyOps",
        BSON_ARRAY(BSON("op" << "i"
                             << "ns" << nss.ns_forTest() << "ui" << testUuid() << "o"
                             << BSON("_id" << insertId) << "o2" << BSON("_id" << insertId))));
    if (partialTxn) {
        oField.append("partialTxn", true);
    }
    if (count) {
        oField.append("count", *count);
    }
    auto entry = makeOplogEntry(OpTypeEnum::kCommand,
                                nss.getCommandNS(),
                                oField.obj(),
                                testUuid(),
                                boost::none,  // fromMigrate
                                boost::none,  // o2 field
                                opTime,
                                sessionInfo,
                                prevOpTime);
    return unittest::assertGet(repl::OplogEntry::parse(entry.getEntry().toBSON().addField(
        BSON(repl::OplogEntry::kMultiOpTypeFieldName
             << repl::MultiOplogEntryType::kApplyOpsAppliedAtomically)
            .firstElement())));
}

// The previous statement has fallen off the oplog. Bounding the unwind by 'count' means the batch's
// own entries suffice, so a truncated predecessor is not a spurious ChangeStreamHistoryLost.
TEST_F(ChangeStreamStageTest, RetryableAtomicBatchUnwindToleratesTruncatedPreviousStatement) {
    OperationSessionInfo sessionInfo;
    sessionInfo.setTxnNumber(1);
    sessionInfo.setSessionId(makeLogicalSessionIdForTest());

    // Statement 0 is not built at all: it stands in for a statement truncated from the oplog.
    // Statement 1's first entry links to where it used to be.
    repl::OpTime truncatedStmt0OpTime(Timestamp(100, 1), 1);
    repl::OpTime stmt1FirstOpTime(Timestamp(100, 2), 1);
    repl::OpTime stmt1TerminalOpTime(Timestamp(100, 3), 1);
    auto stmt1First = makeAtomicBatchEntry(
        sessionInfo, stmt1FirstOpTime, truncatedStmt0OpTime, 456, /*partialTxn=*/true);
    auto stmt1Terminal = makeAtomicBatchEntry(sessionInfo,
                                              stmt1TerminalOpTime,
                                              stmt1FirstOpTime,
                                              789,
                                              /*partialTxn=*/false,
                                              /*count=*/2);

    auto execPipeline = makeExecPipeline(stmt1Terminal, kDefaultSpec);
    auto transform = execPipeline->getStages()[3].get();
    invariant(dynamic_cast<exec::agg::ChangeStreamTransformStage*>(transform) != nullptr);

    // The mock has only statement 1's entries. Reaching for statement 0 would raise
    // IncompleteTransactionHistory, which the stage surfaces as ChangeStreamHistoryLost.
    getExpCtx()->setMongoProcessInterface(std::make_unique<ChangeStreamMockMongoInterface>(
        std::vector<repl::OplogEntry>{stmt1Terminal, stmt1First}));

    for (int expectedId : {456, 789}) {
        auto next = transform->getNext();
        ASSERT(next.isAdvanced());
        auto nextDoc = next.releaseDocument();
        ASSERT_EQ(nextDoc[DSChangeStream::kFullDocumentField]["_id"].getInt(), expectedId);
    }
    ASSERT(transform->getNext().isEOF());
}

// A single-entry atomic batch's prevOpTime is purely a session-history link, so the unwind must
// not walk it at all. The link points at an entry the mock cannot supply, so any walk fails.
TEST_F(ChangeStreamStageTest, RetryableAtomicBatchSingleEntryUnwindSkipsChainWalk) {
    OperationSessionInfo sessionInfo;
    sessionInfo.setTxnNumber(1);
    sessionInfo.setSessionId(makeLogicalSessionIdForTest());

    // A single-entry batch: no 'count', and prevOpTime links to a statement the mock cannot supply.
    repl::OpTime unreachablePrevOpTime(Timestamp(100, 1), 1);
    auto entry = makeAtomicBatchEntry(
        sessionInfo, repl::OpTime(Timestamp(100, 2), 1), unreachablePrevOpTime, 123);

    auto execPipeline = makeExecPipeline(entry, kDefaultSpec);
    auto transform = execPipeline->getStages()[3].get();
    invariant(dynamic_cast<exec::agg::ChangeStreamTransformStage*>(transform) != nullptr);

    // Only the entry itself is available; there is nothing behind it to walk to.
    getExpCtx()->setMongoProcessInterface(
        std::make_unique<ChangeStreamMockMongoInterface>(std::vector<repl::OplogEntry>{entry}));

    auto next = transform->getNext();
    ASSERT(next.isAdvanced());
    ASSERT_EQ(next.releaseDocument()[DSChangeStream::kFullDocumentField]["_id"].getInt(), 123);
    ASSERT(transform->getNext().isEOF());
}

TEST_F(ChangeStreamStageTest, TransactionWithEmptyOplogEntries) {
    OperationSessionInfo sessionInfo;
    sessionInfo.setTxnNumber(1);
    sessionInfo.setSessionId(makeLogicalSessionIdForTest());

    // Create a transaction that is chained across 5 applyOps oplog entries. The first, third, and
    // final oplog entries in the transaction chain contain empty applyOps arrays. The test verifies
    // that change streams (1) correctly detect the transaction chain despite the fact that the
    // final applyOps, which implicitly commits the transaction, is empty; and (2) behaves correctly
    // upon encountering empty applyOps at other stages of the transaction chain.
    repl::OpTime applyOpsOpTime1(Timestamp(100, 1), 1);
    Document applyOps1{
        {"applyOps", V{std::vector<Document>{}}},
        {"partialTxn", true},
    };

    auto transactionEntry1 = makeOplogEntry(OpTypeEnum::kCommand,
                                            nss.getCommandNS(),
                                            applyOps1.toBson(),
                                            testUuid(),
                                            boost::none,  // fromMigrate
                                            boost::none,  // o2 field
                                            applyOpsOpTime1,
                                            sessionInfo,
                                            repl::OpTime());

    repl::OpTime applyOpsOpTime2(Timestamp(100, 2), 1);
    Document applyOps2{
        {"applyOps",
         V{std::vector<Document>{
             D{{"op", "i"sv},
               {"ns", nss.ns_forTest()},
               {"ui", testUuid()},
               {"o", V{Document{{"_id", 123}}}},
               {"o2", V{Document{{"_id", 123}}}}},
         }}},
        {"partialTxn", true},
    };

    auto transactionEntry2 = makeOplogEntry(OpTypeEnum::kCommand,
                                            nss.getCommandNS(),
                                            applyOps2.toBson(),
                                            testUuid(),
                                            boost::none,  // fromMigrate
                                            boost::none,  // o2 field
                                            applyOpsOpTime2,
                                            sessionInfo,
                                            applyOpsOpTime1);

    repl::OpTime applyOpsOpTime3(Timestamp(100, 3), 1);
    Document applyOps3{
        {"applyOps", V{std::vector<Document>{}}},
        {"partialTxn", true},
    };

    auto transactionEntry3 = makeOplogEntry(OpTypeEnum::kCommand,
                                            nss.getCommandNS(),
                                            applyOps3.toBson(),
                                            testUuid(),
                                            boost::none,  // fromMigrate
                                            boost::none,  // o2 field
                                            applyOpsOpTime3,
                                            sessionInfo,
                                            applyOpsOpTime2);

    repl::OpTime applyOpsOpTime4(Timestamp(100, 4), 1);
    Document applyOps4{
        {"applyOps",
         V{std::vector<Document>{D{{"op", "i"sv},
                                   {"ns", nss.ns_forTest()},
                                   {"ui", testUuid()},
                                   {"o", V{Document{{"_id", 456}}}},
                                   {"o2", V{Document{{"_id", 456}}}}}}}},
        {"partialTxn", true},
    };

    auto transactionEntry4 = makeOplogEntry(OpTypeEnum::kCommand,
                                            nss.getCommandNS(),
                                            applyOps4.toBson(),
                                            testUuid(),
                                            boost::none,  // fromMigrate
                                            boost::none,  // o2 field
                                            applyOpsOpTime4,
                                            sessionInfo,
                                            applyOpsOpTime3);

    repl::OpTime applyOpsOpTime5(Timestamp(100, 5), 1);
    Document applyOps5{
        {"applyOps", V{std::vector<Document>{}}},
        /* The absence of the "partialTxn" and "prepare" fields indicates that this command commits
           the transaction. */
    };

    auto transactionEntry5 = makeOplogEntry(OpTypeEnum::kCommand,
                                            nss.getCommandNS(),
                                            applyOps5.toBson(),
                                            testUuid(),
                                            boost::none,  // fromMigrate
                                            boost::none,  // o2 field
                                            applyOpsOpTime5,
                                            sessionInfo,
                                            applyOpsOpTime4);

    // We do not use the checkTransformation() pattern that other tests use since we expect multiple
    // documents to be returned from one applyOps.
    auto execPipeline = makeExecPipeline(transactionEntry5);
    auto transform = execPipeline->getStages()[3].get();
    invariant(dynamic_cast<exec::agg::ChangeStreamTransformStage*>(transform) != nullptr);

    // Populate the MockTransactionHistoryEditor in reverse chronological order.
    getExpCtx()->setMongoProcessInterface(std::make_unique<ChangeStreamMockMongoInterface>(
        std::vector<repl::OplogEntry>{transactionEntry5,
                                      transactionEntry4,
                                      transactionEntry3,
                                      transactionEntry2,
                                      transactionEntry1}));

    // We should get three documents from the change stream, based on the documents in the two
    // applyOps entries.
    auto next = transform->getNext();
    ASSERT(next.isAdvanced());
    auto nextDoc = next.releaseDocument();
    ASSERT_EQ(nextDoc[DSChangeStream::kTxnNumberField].getLong(), *sessionInfo.getTxnNumber());
    ASSERT_EQ(nextDoc[DSChangeStream::kOperationTypeField].getString(),
              DSChangeStream::kInsertOpType);
    ASSERT_EQ(nextDoc[DSChangeStream::kFullDocumentField]["_id"].getInt(), 123);
    ASSERT_EQ(
        nextDoc["lsid"].getDocument().toBson().woCompare(sessionInfo.getSessionId()->toBSON()), 0);
    auto resumeToken = ResumeToken::parse(nextDoc["_id"].getDocument()).toDocument();
    ASSERT_DOCUMENT_EQ(resumeToken,
                       makeResumeToken(applyOpsOpTime5.getTimestamp(),
                                       testUuid(),
                                       V{D{{"_id", 123}}},
                                       DSChangeStream::kInsertOpType,
                                       ResumeTokenData::FromInvalidate::kNotFromInvalidate,
                                       0));

    next = transform->getNext();
    ASSERT(next.isAdvanced());
    nextDoc = next.releaseDocument();
    ASSERT_EQ(nextDoc[DSChangeStream::kTxnNumberField].getLong(), *sessionInfo.getTxnNumber());
    ASSERT_EQ(nextDoc[DSChangeStream::kOperationTypeField].getString(),
              DSChangeStream::kInsertOpType);
    ASSERT_EQ(nextDoc[DSChangeStream::kFullDocumentField]["_id"].getInt(), 456);
    ASSERT_EQ(
        nextDoc["lsid"].getDocument().toBson().woCompare(sessionInfo.getSessionId()->toBSON()), 0);
    resumeToken = ResumeToken::parse(nextDoc["_id"].getDocument()).toDocument();
    ASSERT_DOCUMENT_EQ(resumeToken,
                       makeResumeToken(applyOpsOpTime5.getTimestamp(),
                                       testUuid(),
                                       V{D{{"_id", 456}}},
                                       DSChangeStream::kInsertOpType,
                                       ResumeTokenData::FromInvalidate::kNotFromInvalidate,
                                       1));
}

TEST_F(ChangeStreamStageTest, TransactionWithOnlyEmptyOplogEntries) {
    OperationSessionInfo sessionInfo;
    sessionInfo.setTxnNumber(1);
    sessionInfo.setSessionId(makeLogicalSessionIdForTest());

    // Create a transaction that is chained across 2 applyOps oplog entries. This test verifies that
    // a change stream correctly reads an empty transaction and does not observe any events from it.
    repl::OpTime applyOpsOpTime1(Timestamp(100, 1), 1);
    Document applyOps1{
        {"applyOps", V{std::vector<Document>{}}},
        {"partialTxn", true},
    };

    auto transactionEntry1 = makeOplogEntry(OpTypeEnum::kCommand,
                                            nss.getCommandNS(),
                                            applyOps1.toBson(),
                                            testUuid(),
                                            boost::none,  // fromMigrate
                                            boost::none,  // o2 field
                                            applyOpsOpTime1,
                                            sessionInfo,
                                            repl::OpTime());

    repl::OpTime applyOpsOpTime2(Timestamp(100, 2), 1);
    Document applyOps2{
        {"applyOps", V{std::vector<Document>{}}},
        /* The absence of the "partialTxn" and "prepare" fields indicates that this command commits
           the transaction. */
    };

    auto transactionEntry2 = makeOplogEntry(OpTypeEnum::kCommand,
                                            nss.getCommandNS(),
                                            applyOps2.toBson(),
                                            testUuid(),
                                            boost::none,  // fromMigrate
                                            boost::none,  // o2 field
                                            applyOpsOpTime2,
                                            sessionInfo,
                                            applyOpsOpTime1);

    // We do not use the checkTransformation() pattern that other tests use since we expect multiple
    // documents to be returned from one applyOps.
    auto execPipeline = makeExecPipeline(transactionEntry2);
    auto transform = execPipeline->getStages()[3].get();
    invariant(dynamic_cast<exec::agg::ChangeStreamTransformStage*>(transform) != nullptr);

    // Populate the MockTransactionHistoryEditor in reverse chronological order.
    getExpCtx()->setMongoProcessInterface(std::make_unique<ChangeStreamMockMongoInterface>(
        std::vector<repl::OplogEntry>{transactionEntry2, transactionEntry1}));

    // We should get three documents from the change stream, based on the documents in the two
    // applyOps entries.
    auto next = transform->getNext();
    ASSERT(!next.isAdvanced());
}

TEST_F(ChangeStreamStageTest, PreparedTransactionWithMultipleOplogEntries) {
    OperationSessionInfo sessionInfo;
    sessionInfo.setTxnNumber(1);
    sessionInfo.setSessionId(makeLogicalSessionIdForTest());

    // Create two applyOps entries that together represent a whole transaction.
    repl::OpTime applyOpsOpTime1(Timestamp(99, 1), 1);
    Document applyOps1{
        {"applyOps",
         V{std::vector<Document>{
             D{{"op", "i"sv},
               {"ns", nss.ns_forTest()},
               {"ui", testUuid()},
               {"o", V{D{{"_id", 123}}}},
               {"o2", V{D{{"_id", 123}}}}},
             D{{"op", "i"sv},
               {"ns", nss.ns_forTest()},
               {"ui", testUuid()},
               {"o", V{D{{"_id", 456}}}},
               {"o2", V{D{{"_id", 456}}}}},
         }}},
        {"partialTxn", true},
    };

    auto transactionEntry1 = makeOplogEntry(OpTypeEnum::kCommand,
                                            nss.getCommandNS(),
                                            applyOps1.toBson(),
                                            testUuid(),
                                            boost::none,  // fromMigrate
                                            boost::none,  // o2 field
                                            applyOpsOpTime1,
                                            sessionInfo,
                                            repl::OpTime());

    repl::OpTime applyOpsOpTime2(Timestamp(99, 2), 1);
    Document applyOps2{
        {"applyOps",
         V{std::vector<Document>{
             D{{"op", "i"sv},
               {"ns", nss.ns_forTest()},
               {"ui", testUuid()},
               {"o", V{D{{"_id", 789}}}},
               {"o2", V{D{{"_id", 789}}}}},
         }}},
        {"prepare", true},
    };

    auto transactionEntry2 = makeOplogEntry(OpTypeEnum::kCommand,
                                            nss.getCommandNS(),
                                            applyOps2.toBson(),
                                            testUuid(),
                                            boost::none,  // fromMigrate
                                            boost::none,  // o2 field
                                            applyOpsOpTime2,
                                            sessionInfo,
                                            applyOpsOpTime1);

    // Create an oplog entry representing the commit for the prepared transaction.
    auto commitEntry = repl::DurableOplogEntry(
        kDefaultOpTime,                   // optime
        OpTypeEnum::kCommand,             // opType
        nss.getCommandNS(),               // namespace
        boost::none,                      // uuid
        boost::none,                      // fromMigrate
        boost::none,                      // checkExistenceForDiffInsert
        boost::none,                      // versionContext
        repl::OplogEntry::kOplogVersion,  // version
        BSON("commitTransaction" << 1 << "commitTimestamp" << kDefaultCommitTs),  // o
        boost::none,                                                              // o2
        sessionInfo,                                                              // sessionInfo
        boost::none,                                                              // upsert
        Date_t(),                                                                 // wall clock time
        {},                                                                       // statement ids
        applyOpsOpTime2,  // optime of previous write within same transaction
        boost::none,      // pre-image optime
        boost::none,      // post-image optime
        boost::none,      // ShardId of resharding recipient
        boost::none,      // _id
        boost::none);     // needsRetryImage

    // We do not use the checkTransformation() pattern that other tests use since we expect multiple
    // documents to be returned from one applyOps.
    auto execPipeline = makeExecPipeline(commitEntry);
    auto transform = execPipeline->getStages()[3].get();
    invariant(dynamic_cast<exec::agg::ChangeStreamTransformStage*>(transform) != nullptr);

    // Populate the MockTransactionHistoryEditor in reverse chronological order.
    getExpCtx()->setMongoProcessInterface(std::make_unique<ChangeStreamMockMongoInterface>(
        std::vector<repl::OplogEntry>{commitEntry, transactionEntry2, transactionEntry1}));

    // We should get three documents from the change stream, based on the documents in the two
    // applyOps entries.
    auto next = transform->getNext();
    ASSERT(next.isAdvanced());
    auto nextDoc = next.releaseDocument();
    ASSERT_EQ(nextDoc[DSChangeStream::kTxnNumberField].getLong(), *sessionInfo.getTxnNumber());
    ASSERT_EQ(nextDoc[DSChangeStream::kOperationTypeField].getString(),
              DSChangeStream::kInsertOpType);
    ASSERT_EQ(nextDoc[DSChangeStream::kFullDocumentField]["_id"].getInt(), 123);
    ASSERT_EQ(
        nextDoc["lsid"].getDocument().toBson().woCompare(sessionInfo.getSessionId()->toBSON()), 0);
    auto resumeToken = ResumeToken::parse(nextDoc["_id"].getDocument()).toDocument();
    ASSERT_DOCUMENT_EQ(
        resumeToken,
        makeResumeToken(kDefaultOpTime.getTimestamp(),  // Timestamp of the commitCommand.
                        testUuid(),
                        V{D{{"_id", 123}}},
                        DSChangeStream::kInsertOpType,
                        ResumeTokenData::FromInvalidate::kNotFromInvalidate,
                        0));

    next = transform->getNext();
    ASSERT(next.isAdvanced());
    nextDoc = next.releaseDocument();
    ASSERT_EQ(nextDoc[DSChangeStream::kTxnNumberField].getLong(), *sessionInfo.getTxnNumber());
    ASSERT_EQ(nextDoc[DSChangeStream::kOperationTypeField].getString(),
              DSChangeStream::kInsertOpType);
    ASSERT_EQ(nextDoc[DSChangeStream::kFullDocumentField]["_id"].getInt(), 456);
    ASSERT_EQ(
        nextDoc["lsid"].getDocument().toBson().woCompare(sessionInfo.getSessionId()->toBSON()), 0);
    resumeToken = ResumeToken::parse(nextDoc["_id"].getDocument()).toDocument();
    ASSERT_DOCUMENT_EQ(
        resumeToken,
        makeResumeToken(kDefaultOpTime.getTimestamp(),  // Timestamp of the commitCommand.
                        testUuid(),
                        V{D{{"_id", 456}}},
                        DSChangeStream::kInsertOpType,
                        ResumeTokenData::FromInvalidate::kNotFromInvalidate,
                        1));

    next = transform->getNext();
    ASSERT(next.isAdvanced());
    nextDoc = next.releaseDocument();
    ASSERT_EQ(nextDoc[DSChangeStream::kTxnNumberField].getLong(), *sessionInfo.getTxnNumber());
    ASSERT_EQ(nextDoc[DSChangeStream::kOperationTypeField].getString(),
              DSChangeStream::kInsertOpType);
    ASSERT_EQ(nextDoc[DSChangeStream::kFullDocumentField]["_id"].getInt(), 789);
    ASSERT_EQ(
        nextDoc["lsid"].getDocument().toBson().woCompare(sessionInfo.getSessionId()->toBSON()), 0);
    resumeToken = ResumeToken::parse(nextDoc["_id"].getDocument()).toDocument();
    ASSERT_DOCUMENT_EQ(
        resumeToken,
        makeResumeToken(kDefaultOpTime.getTimestamp(),  // Timestamp of the commitCommand.
                        testUuid(),
                        V{D{{"_id", 789}}},
                        DSChangeStream::kInsertOpType,
                        ResumeTokenData::FromInvalidate::kNotFromInvalidate,
                        2));

    next = transform->getNext();
    ASSERT(!next.isAdvanced());
}

TEST_F(ChangeStreamStageTest, PreparedTransactionEndingWithEmptyApplyOps) {
    OperationSessionInfo sessionInfo;
    sessionInfo.setTxnNumber(1);
    sessionInfo.setSessionId(makeLogicalSessionIdForTest());

    // Create two applyOps entries that together represent a whole transaction.
    repl::OpTime applyOpsOpTime1(Timestamp(99, 1), 1);
    Document applyOps1{
        {"applyOps",
         V{std::vector<Document>{
             D{{"op", "i"sv},
               {"ns", nss.ns_forTest()},
               {"ui", testUuid()},
               {"o", V{D{{"_id", 123}}}},
               {"o2", V{D{{"_id", 123}}}}},
             D{{"op", "i"sv},
               {"ns", nss.ns_forTest()},
               {"ui", testUuid()},
               {"o", V{D{{"_id", 456}}}},
               {"o2", V{D{{"_id", 456}}}}},
         }}},
        {"partialTxn", true},
    };

    auto transactionEntry1 = makeOplogEntry(OpTypeEnum::kCommand,
                                            nss.getCommandNS(),
                                            applyOps1.toBson(),
                                            testUuid(),
                                            boost::none,  // fromMigrate
                                            boost::none,  // o2 field
                                            applyOpsOpTime1,
                                            sessionInfo,
                                            repl::OpTime());

    repl::OpTime applyOpsOpTime2(Timestamp(99, 2), 1);
    Document applyOps2{
        {"applyOps", V{std::vector<Document>{}}},
        {"prepare", true},
    };

    // The second applyOps is empty.
    auto transactionEntry2 = makeOplogEntry(OpTypeEnum::kCommand,
                                            nss.getCommandNS(),
                                            applyOps2.toBson(),
                                            testUuid(),
                                            boost::none,  // fromMigrate
                                            boost::none,  // o2 field
                                            applyOpsOpTime2,
                                            sessionInfo,
                                            applyOpsOpTime1);

    // Create an oplog entry representing the commit for the prepared transaction.
    auto commitEntry = repl::DurableOplogEntry(
        kDefaultOpTime,                   // optime
        OpTypeEnum::kCommand,             // opType
        nss.getCommandNS(),               // namespace
        boost::none,                      // uuid
        boost::none,                      // fromMigrate
        boost::none,                      // checkExistenceForDiffInsert
        boost::none,                      // versionContext
        repl::OplogEntry::kOplogVersion,  // version
        BSON("commitTransaction" << 1 << "commitTimestamp" << kDefaultCommitTs),  // o
        boost::none,                                                              // o2
        sessionInfo,                                                              // sessionInfo
        boost::none,                                                              // upsert
        Date_t(),                                                                 // wall clock time
        {},                                                                       // statement ids
        applyOpsOpTime2,  // optime of previous write within same transaction
        boost::none,      // pre-image optime
        boost::none,      // post-image optime
        boost::none,      // ShardId of resharding recipient
        boost::none,      // _id
        boost::none);     // needsRetryImage

    // We do not use the checkTransformation() pattern that other tests use since we expect
    // multiple documents to be returned from one applyOps.
    auto execPipeline = makeExecPipeline(commitEntry, kDefaultSpec);
    auto transform = execPipeline->getStages()[3].get();
    invariant(dynamic_cast<exec::agg::ChangeStreamTransformStage*>(transform) != nullptr);

    // Populate the MockTransactionHistoryEditor in reverse chronological order.
    getExpCtx()->setMongoProcessInterface(std::make_unique<ChangeStreamMockMongoInterface>(
        std::vector<repl::OplogEntry>{commitEntry, transactionEntry2, transactionEntry1}));

    // We should get two documents from the change stream, based on the documents in the
    // non-empty applyOps entry.
    auto next = transform->getNext();
    ASSERT(next.isAdvanced());
    auto nextDoc = next.releaseDocument();
    ASSERT_EQ(nextDoc[DSChangeStream::kTxnNumberField].getLong(), *sessionInfo.getTxnNumber());
    ASSERT_EQ(nextDoc[DSChangeStream::kOperationTypeField].getString(),
              DSChangeStream::kInsertOpType);
    ASSERT_EQ(nextDoc[DSChangeStream::kFullDocumentField]["_id"].getInt(), 123);
    assertCommitTimestamp(/*showCommitTimestamp=*/false, nextDoc);
    ASSERT_EQ(
        nextDoc["lsid"].getDocument().toBson().woCompare(sessionInfo.getSessionId()->toBSON()), 0);
    auto resumeToken = ResumeToken::parse(nextDoc["_id"].getDocument()).toDocument();
    ASSERT_DOCUMENT_EQ(
        resumeToken,
        makeResumeToken(kDefaultOpTime.getTimestamp(),  // Timestamp of the commitCommand.
                        testUuid(),
                        V{D{{"_id", 123}}},
                        DSChangeStream::kInsertOpType,
                        ResumeTokenData::FromInvalidate::kNotFromInvalidate,
                        0));

    next = transform->getNext();
    ASSERT(next.isAdvanced());
    nextDoc = next.releaseDocument();
    ASSERT_EQ(nextDoc[DSChangeStream::kTxnNumberField].getLong(), *sessionInfo.getTxnNumber());
    ASSERT_EQ(nextDoc[DSChangeStream::kOperationTypeField].getString(),
              DSChangeStream::kInsertOpType);
    ASSERT_EQ(nextDoc[DSChangeStream::kFullDocumentField]["_id"].getInt(), 456);
    assertCommitTimestamp(/*showCommitTimestamp=*/false, nextDoc);
    ASSERT_EQ(
        nextDoc["lsid"].getDocument().toBson().woCompare(sessionInfo.getSessionId()->toBSON()), 0);
    resumeToken = ResumeToken::parse(nextDoc["_id"].getDocument()).toDocument();
    ASSERT_DOCUMENT_EQ(
        resumeToken,
        makeResumeToken(kDefaultOpTime.getTimestamp(),  // Timestamp of the commitCommand.
                        testUuid(),
                        V{D{{"_id", 456}}},
                        DSChangeStream::kInsertOpType,
                        ResumeTokenData::FromInvalidate::kNotFromInvalidate,
                        1));

    next = transform->getNext();
    ASSERT(!next.isAdvanced());
}

TEST_F(ChangeStreamStageTest, TransformApplyOps) {
    // Doesn't use the checkTransformation() pattern that other tests use since we expect multiple
    // documents to be returned from one applyOps.
    Document applyOpsDoc{
        {"applyOps",
         Value{std::vector<Document>{
             Document{{"op", "i"sv},
                      {"ns", nss.ns_forTest()},
                      {"ui", testUuid()},
                      {"o", Value{Document{{"_id", 123}, {"x", "hallo"sv}}}}},
             Document{{"op", "u"sv},
                      {"ns", nss.ns_forTest()},
                      {"ui", testUuid()},
                      {"o",
                       Value{Document{
                           {"diff", Value{Document{{"u", Value{Document{{"x", "hallo 2"sv}}}}}}},
                           {"$v", 2}}}},
                      {"o2", Value{Document{{"_id", 123}}}}},
             // Operation on another namespace which should be skipped.
             Document{{"op", "i"sv},
                      {"ns", "someotherdb.collname"sv},
                      {"ui", UUID::gen()},
                      {"o", Value{Document{{"_id", 0}, {"x", "Should not read this!"sv}}}}},
         }}},
    };
    LogicalSessionFromClient lsid = testLsid();
    std::vector<Document> results = getApplyOpsResults(applyOpsDoc, lsid);

    // The third document should be skipped.
    ASSERT_EQ(results.size(), 2u);

    // Check that the first document is correct.
    auto nextDoc = results[0];
    ASSERT_EQ(nextDoc["txnNumber"].getLong(), 0LL);
    ASSERT_EQ(nextDoc[DSChangeStream::kOperationTypeField].getString(),
              DSChangeStream::kInsertOpType);
    ASSERT_EQ(nextDoc[DSChangeStream::kFullDocumentField]["_id"].getInt(), 123);
    ASSERT_EQ(nextDoc[DSChangeStream::kFullDocumentField]["x"].getString(), "hallo");
    ASSERT_EQ(nextDoc["lsid"].getDocument().toBson().woCompare(lsid.toBSON()), 0);

    // Check the second document.
    nextDoc = results[1];
    ASSERT_EQ(nextDoc["txnNumber"].getLong(), 0LL);
    ASSERT_EQ(nextDoc[DSChangeStream::kOperationTypeField].getString(),
              DSChangeStream::kUpdateOpType);
    ASSERT_EQ(nextDoc[DSChangeStream::kDocumentKeyField]["_id"].getInt(), 123);
    ASSERT_EQ(nextDoc[DSChangeStream::kUpdateDescriptionField]["updatedFields"]["x"].getString(),
              "hallo 2");
    ASSERT_EQ(nextDoc["lsid"].getDocument().toBson().woCompare(lsid.toBSON()), 0);

    // The third document is skipped.
}

TEST_F(ChangeStreamStageTest, TransformApplyOpsWithCreateOperation) {
    // Enable the endOfTransaction synthesis path so this test produces an EOT change event.
    unittest::ServerParameterGuard eotFlag("featureFlagEndOfTransactionChangeEventSynthesis", true);
    unittest::ServerParameterGuard eotParam("allowEndOfTransaction", true);
    // Doesn't use the checkTransformation() pattern that other tests use since we expect multiple
    // documents to be returned from one applyOps.
    const auto spec =
        BSON(DSChangeStream::kStageName
             << BSON("showExpandedEvents" << true << "showEndOfTransaction" << "whenAvailable"));
    Document idIndexDef = Document{{"v", 2}, {"key", D{{"_id", 1}}}};
    Document applyOpsDoc{
        {"applyOps",
         Value{std::vector<Document>{
             Document{{"op", "c"sv},
                      {"ns", std::string(nss.db_forTest()) + ".$cmd"},
                      {"ui", testUuid()},
                      {"o", Value{Document{{"create", nss.coll()}, {"idIndex", idIndexDef}}}},
                      {"ts", Timestamp(0, 1)}},
             Document{{"op", "i"sv},
                      {"ns", nss.ns_forTest()},
                      {"ui", testUuid()},
                      {"o", Value{Document{{"_id", 123}, {"x", "hallo"sv}}}}},
             Document{
                 {"op", "c"sv},
                 {"ns", std::string(nss.db_forTest()) + ".$cmd"},
                 {"ui", UUID::gen()},
                 // Operation on another collection which should be skipped.
                 {"o", Value{Document{{"create", "otherCollection"sv}, {"idIndex", idIndexDef}}}}},
         }}},
        {"allowEndOfTransaction", true},
    };
    LogicalSessionFromClient lsid = testLsid();
    std::vector<Document> results = getApplyOpsResults(applyOpsDoc, lsid, spec);

    size_t expectedSize = 3;

    // The create operation should be skipped.
    ASSERT_EQ(results.size(), expectedSize);

    // Check that the first document is correct.
    auto nextDoc = results[0];
    ASSERT_EQ(nextDoc["txnNumber"].getLong(), 0LL);
    ASSERT_EQ(nextDoc[DSChangeStream::kOperationTypeField].getString(),
              DSChangeStream::kCreateOpType);
    ASSERT_VALUE_EQ(nextDoc[DSChangeStream::kOperationDescriptionField],
                    Value(Document{{"idIndex", idIndexDef}}));
    ASSERT_EQ(nextDoc["lsid"].getDocument().toBson().woCompare(lsid.toBSON()), 0);
    ASSERT_EQ(nextDoc[DSChangeStream::kNsTypeField].getString(), "collection"sv);
    ASSERT_EQ(ResumeToken::parse(nextDoc["_id"].getDocument()).getData().txnOpIndex, 0);

    // Check the second document.
    nextDoc = results[1];
    ASSERT_EQ(nextDoc["txnNumber"].getLong(), 0LL);
    ASSERT_EQ(nextDoc[DSChangeStream::kOperationTypeField].getString(),
              DSChangeStream::kInsertOpType);
    ASSERT_EQ(nextDoc[DSChangeStream::kFullDocumentField]["_id"].getInt(), 123);
    ASSERT_EQ(nextDoc[DSChangeStream::kFullDocumentField]["x"].getString(), "hallo");
    ASSERT_EQ(nextDoc["lsid"].getDocument().toBson().woCompare(lsid.toBSON()), 0);
    ASSERT_EQ(ResumeToken::parse(nextDoc["_id"].getDocument()).getData().txnOpIndex, 1);

    // The third document in applyOps is skipped, so the third document of the result is
    // endOfTransaction.
    nextDoc = results[2];
    ASSERT_EQ(nextDoc[DSChangeStream::kOperationTypeField].getString(),
              DSChangeStream::kEndOfTransactionOpType);
    ASSERT_EQ(nextDoc["txnNumber"].getLong(), 0LL);
    ASSERT_EQ(nextDoc["lsid"].getDocument().toBson().woCompare(lsid.toBSON()), 0);
    auto operationDescription = nextDoc[DSChangeStream::kOperationDescriptionField];
    ASSERT_EQ(operationDescription["txnNumber"].getLong(), 0LL);
    ASSERT_EQ(operationDescription["lsid"].getDocument().toBson().woCompare(lsid.toBSON()), 0);
    // The synthesized endOfTransaction event uses the reserved index.
    ASSERT_EQ(ResumeToken::parse(nextDoc["_id"].getDocument()).getData().txnOpIndex,
              kEndOfTransactionTxnOpIndex);
}

// Helper class for testing that an unexpected command type is unwound inside a transactional
// applyOps oplog entry throws an expected assertion.
class ChangeStreamUnwindTransactionApplyOpsDeathTest : public ChangeStreamStageTestDeathTest {
public:
    void assertThrowsUnexpectedOpInApplyOpsAssertion(const Document& commandDoc) {
        unittest::ServerParameterGuard eotFlag("featureFlagEndOfTransactionChangeEventSynthesis",
                                               true);
        unittest::ServerParameterGuard eotParam("allowEndOfTransaction", true);

        const auto spec =
            BSON(DSChangeStream::kStageName << BSON("showEndOfTransaction" << "whenAvailable"));

        Document applyOpsDoc{{"applyOps", Value{std::vector<Document>{commandDoc}}},
                             {"allowEndOfTransaction", true}};

        LogicalSessionFromClient lsid = testLsid();
        ASSERT_THROWS_CODE(
            getApplyOpsResults(applyOpsDoc, lsid, spec), AssertionException, 7694300);
    }
};

DEATH_TEST_REGEX_F(ChangeStreamUnwindTransactionApplyOpsDeathTest,
                   TransformApplyOpsWithCollModOperation,
                   "Tripwire assertion.*7694300") {
    assertThrowsUnexpectedOpInApplyOpsAssertion(
        Document{{"op", "c"sv},
                 {"ns", std::string(nss.db_forTest()) + ".$cmd"},
                 {"ui", testUuid()},
                 {"o", Value{Document{{"collMod", nss.coll()}}}},
                 // collMod handler reads o2 for stateBeforeChange (collectionOptions_old,
                 // indexOptions_old); provide an empty document to avoid a crash on missing o2.
                 {"o2", Value{Document{}}}});
}

DEATH_TEST_REGEX_F(ChangeStreamUnwindTransactionApplyOpsDeathTest,
                   TransformApplyOpsWithDropOperation,
                   "Tripwire assertion.*7694300") {
    assertThrowsUnexpectedOpInApplyOpsAssertion(
        Document{{"op", "c"sv},
                 {"ns", std::string(nss.db_forTest()) + ".$cmd"},
                 {"ui", testUuid()},
                 {"o", Value{Document{{"drop", nss.coll()}}}}});
}

DEATH_TEST_REGEX_F(ChangeStreamUnwindTransactionApplyOpsDeathTest,
                   TransformApplyOpsWithDropIndexesOperation,
                   "Tripwire assertion.*7694300") {
    assertThrowsUnexpectedOpInApplyOpsAssertion(
        Document{{"op", "c"sv},
                 {"ns", std::string(nss.db_forTest()) + ".$cmd"},
                 {"ui", testUuid()},
                 {"o", Value{Document{{"dropIndexes", nss.coll()}, {"index", "x_1"sv}}}},
                 // dropIndexes handler reads o2 as the index spec for operationDescription.
                 {"o2", Value{Document{{"key", Document{{"x", 1}}}, {"name", "x_1"sv}}}}});
}

TEST_F(ChangeStreamStageTest, ClusterTimeMatchesOplogEntry) {
    const Timestamp ts(3, 45);
    const long long term = 4;
    const auto opTime = repl::OpTime(ts, term);

    // Test the 'clusterTime' field is copied from the oplog entry for an update.
    BSONObj diff = BSON("u" << BSON("y" << 1));
    BSONObj o = BSON("diff" << diff << "$v" << 2);
    BSONObj o2 = BSON("_id" << 1 << "x" << 2);
    auto updateField = makeOplogEntry(OpTypeEnum::kUpdate,  // op type
                                      nss,                  // namespace
                                      o,                    // o
                                      testUuid(),           // uuid
                                      boost::none,          // fromMigrate
                                      o2,                   // o2
                                      opTime);              // opTime

    const auto expectedUpdateField =
        makeExpectedUpdateEvent(ts,
                                nss,
                                o2,
                                D{{"updatedFields", D{{"y", 1}}},
                                  {"removedFields", std::vector<V>()},
                                  {"truncatedArrays", std::vector<V>()}});
    checkTransformation(updateField, expectedUpdateField);

    // Test the 'clusterTime' field is copied from the oplog entry for a collection drop.
    OplogEntry dropColl =
        createCommand(BSON("drop" << nss.coll()), testUuid(), boost::none, opTime);

    Document expectedDrop{
        {DSChangeStream::kIdField,
         makeResumeToken(ts, testUuid(), Value(), DSChangeStream::kDropCollectionOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kDropCollectionOpType},
        {DSChangeStream::kClusterTimeField, ts},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
    };
    checkTransformation(dropColl, expectedDrop);

    // Test the 'clusterTime' field is copied from the oplog entry for a collection rename.
    NamespaceString otherColl = NamespaceString::createNamespaceString_forTest("test.bar");
    OplogEntry rename = createCommand(
        BSON("renameCollection" << nss.ns_forTest() << "to" << otherColl.ns_forTest()),
        testUuid(),
        boost::none,
        opTime);

    const auto opDesc =
        Value(D{{"to", D{{"db", otherColl.db_forTest()}, {"coll", otherColl.coll()}}}});
    Document expectedRename{
        {DSChangeStream::kRenameTargetNssField,
         D{{"db", otherColl.db_forTest()}, {"coll", otherColl.coll()}}},
        {DSChangeStream::kIdField,
         makeResumeToken(ts, testUuid(), opDesc, DSChangeStream::kRenameCollectionOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kRenameCollectionOpType},
        {DSChangeStream::kClusterTimeField, ts},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
    };
    checkTransformation(rename, expectedRename);
}

TEST_F(ChangeStreamStageTest, MatchFiltersCreateCollectionWhenShowExpandedEventsOff) {
    auto collSpec =
        D{{"create", "foo"sv},
          {"idIndex", D{{"v", 2}, {"key", D{{"_id", 1}}}, {"name", IndexConstants::kIdIndexName}}}};
    OplogEntry createColl = createCommand(collSpec.toBson(), testUuid());
    checkTransformation(createColl, boost::none);
}

TEST_F(ChangeStreamStageTest, MatchFiltersNoOp) {
    auto noOp = makeOplogEntry(OpTypeEnum::kNoop,  // op type
                               {},                 // namespace
                               BSON(repl::kNewPrimaryMsgField << repl::kNewPrimaryMsg));  // o

    checkTransformation(noOp, boost::none);
}

// A `ci` (container insert) is an internal storage operation used for inserting into containers.
// `ci` ops should always be filtered out by the change stream.
TEST_F(ChangeStreamStageTest, MatchFiltersContainerInsert) {
    auto ci = repl::makeContainerInsertOplogEntry(repl::OpTime(Timestamp(10, 10), /*term=*/1),
                                                  "containerIdent"sv,
                                                  1LL,
                                                  BSONBinData("V", 1, BinDataGeneral));

    checkTransformation(ci, boost::none);
}

// A `cd` (container delete) is an internal storage operation used for deleting from containers.
// `cd` ops should always be filtered out by the change stream.
TEST_F(ChangeStreamStageTest, MatchFiltersContainerDelete) {
    auto cd = repl::makeContainerDeleteOplogEntry(
        repl::OpTime(Timestamp(10, 10), /*term=*/1), "containerIdent"sv, 1LL);

    checkTransformation(cd, boost::none);
}

// A `km` (key material) is an internal oplog entry type used for key management.
// `km` ops should always be filtered out by the change stream.
TEST_F(ChangeStreamStageTest, MatchFiltersKeyMaterial) {
    repl::MutableOplogEntry km;
    km.setOpType(repl::OpTypeEnum::kKeyMaterial);
    km.setNss(NamespaceString());

    // Actual content here does not matter.
    km.setObject(BSONObj());
    km.setOpTime(repl::OpTime(kDefaultTs, 0));
    km.setWallClockTime(Date_t());

    checkTransformation(repl::OplogEntry(km.toBSON()), boost::none);
}

TEST_F(ChangeStreamStageTest, DocumentSourceChangeStreamTransformParseValidSupportedEvents) {
    auto expCtx = getExpCtx();
    expCtx->setForPerShardCursor(true);

    for (const auto& supportedEvents :
         {BSONArray(),
          BSON_ARRAY("singleEvent"),
          BSON_ARRAY("CASE" << "case"
                            << "Case"
                            << "insensitive"),  //< Test case sensitivity.
          BSON_ARRAY("someEvent" << "someOtherEvent"
                                 << "yetAnotherEvent")}) {
        BSONObj spec =
            BSON(DocumentSourceChangeStreamTransform::kStageName << BSON(
                     "resumeAfter"
                     << makeResumeToken(kDefaultTs, Value(), Value(), DSChangeStream::kInsertOpType)
                     << "supportedEvents" << supportedEvents));

        auto expected = Value(supportedEvents).getArray();

        auto stage =
            DocumentSourceChangeStreamTransform::createFromBson(spec.firstElement(), expCtx);
        std::vector<Value> serialization;
        stage->serializeToArray(serialization);
        ASSERT_EQ(serialization.size(), 1UL);
        ASSERT_EQ(serialization[0].getType(), BSONType::object);

        auto actualSupportedEvents = serialization[0]
                                         .getDocument()
                                         .getField(DocumentSourceChangeStreamTransform::kStageName)
                                         .getDocument()
                                         .getField("supportedEvents"sv);
        ASSERT_TRUE(actualSupportedEvents.isArray());
        ASSERT_VALUE_EQ(Value(expected), Value(actualSupportedEvents.getArray()));
    }
}

TEST_F(ChangeStreamStageTest, ShowEndOfTransactionSerialization) {
    // The feature flag must be enabled for the option to be accepted.
    unittest::ServerParameterGuard flagGuard("featureFlagEndOfTransactionChangeEventSynthesis",
                                             true);

    // We must also enable the feature flags for v2 change streams and install the required v2 mock.
    unittest::ServerParameterGuard changeStreamReaderV2Enabler("featureFlagChangeStreamReaderV2",
                                                               true);
    unittest::ServerParameterGuard preciseShardTargetingEnabler(
        "featureFlagChangeStreamPreciseShardTargeting", true);

    ScopedChangeStreamReaderBuilderMock readerBuilder(
        std::make_unique<ChangeStreamReaderBuilderMock>(
            [](OperationContext* opCtx, const ChangeStream& changeStream) { return nullptr; },
            [](OperationContext* opCtx, const ChangeStream& changeStream) { return BSONObj(); },
            [](OperationContext* opCtx, const ChangeStream& changeStream) {
                return std::set<std::string>{
                    "moveChunk", "namespacePlacementChanged", "movePrimary"};
            }));

    auto expCtx = getExpCtx();

    auto checkSerialization = [&](BSONObj changeStreamSpec,
                                  boost::optional<std::string_view> expectedValue) {
        ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;

        auto spec = BSON(DSChangeStream::kStageName << changeStreamSpec);
        auto pipeline = DSChangeStream::createFromBson(spec.firstElement(), expCtx);

        bool found = false;
        for (auto& stage : pipeline) {
            if (!stage->isInstanceOf<DocumentSourceChangeStreamTransform>()) {
                continue;
            }

            std::vector<Value> serialization;
            stage->serializeToArray(serialization);
            ASSERT_EQ(serialization.size(), 1UL);
            ASSERT_EQ(serialization[0].getType(), BSONType::object);

            auto serializedSpec = serialization[0]
                                      .getDocument()
                                      .getField(DocumentSourceChangeStreamTransform::kStageName)
                                      .getDocument();
            auto actualValue = serializedSpec.getField("showEndOfTransaction"sv);
            if (expectedValue) {
                ASSERT_FALSE(actualValue.missing());
                ASSERT_EQ(*expectedValue, actualValue.getStringData());
            } else {
                ASSERT_TRUE(actualValue.missing());
            }
            found = true;
        }
        ASSERT_TRUE(found);
    };

    for (auto inRouter : {true, false}) {
        expCtx->setInRouter(inRouter);

        // The option is not set: it must not be serialized.
        checkSerialization(BSONObj(), boost::none);

        // Explicitly set to 'off': it must not be serialized.
        checkSerialization(BSON("showEndOfTransaction" << "off"), boost::none);

        // 'whenAvailable' must be serialized.
        checkSerialization(BSON("showEndOfTransaction" << "whenAvailable"), "whenAvailable"sv);

        // 'required' must be serialized.
        checkSerialization(BSON("showEndOfTransaction" << "required"), "required"sv);
    }
}

// A change stream fixture whose client has a transport session, so it is treated as an external
// network client rather than as an internal thread.
class ChangeStreamStageTestWithSession : public ChangeStreamStageTest {
public:
    std::shared_ptr<transport::Session> makeSession() override {
        return std::make_shared<transport::MockSession>(nullptr);
    }
};

TEST_F(ChangeStreamStageTest, BackfillingStartAtOperationTimeSerializationAndQueryShape) {
    auto expCtx = getExpCtx();
    expCtx->setFromRouter(true);

    const Timestamp backfillFrom(90, 1);
    const BSONObj spec =
        BSON(DocumentSourceChangeStreamTransform::kStageName
             << BSON("startAtOperationTime" << Timestamp(100, 1)
                                            << "backfillingStartAtOperationTime" << backfillFrom));

    auto stage = DocumentSourceChangeStreamTransform::createFromBson(spec.firstElement(), expCtx);

    // Serializing the spec for the shards keeps the internal backfilling start point.
    {
        std::vector<Value> serialization;
        stage->serializeToArray(serialization);
        ASSERT_EQ(serialization.size(), 1UL);
        const auto serializedSpec = serialization[0]
                                        .getDocument()
                                        .getField(DocumentSourceChangeStreamTransform::kStageName)
                                        .getDocument();
        ASSERT_EQ(serializedSpec["backfillingStartAtOperationTime"].getTimestamp(), backfillFrom);
    }

    // Shapifying removes the internal field so it cannot influence the query shape hash.
    {
        std::vector<Value> serialization;
        query_shape::SerializationOptions opts{
            .literalPolicy =
                query_shape::LiteralSerializationPolicy::kToRepresentativeParseableValue};
        stage->serializeToArray(serialization, opts);
        ASSERT_EQ(serialization.size(), 1UL);
        // When shapifying, the internal transform stage serializes under the '$changeStream' name.
        const auto serializedSpec = serialization[0]
                                        .getDocument()
                                        .getField(DocumentSourceChangeStream::kStageName)
                                        .getDocument();
        ASSERT_TRUE(serializedSpec["backfillingStartAtOperationTime"].missing());
    }
}

TEST_F(ChangeStreamStageTest, BackfillingStartAtOperationTimeRejectedFromConsumer) {
    // The internal backfilling start point is accepted only for a command that came from the
    // router; consumer input carrying it is rejected.
    auto expCtx = getExpCtx();
    expCtx->setFromRouter(false);

    const BSONObj spec = BSON(DSChangeStream::kStageName
                              << BSON("startAtOperationTime" << Timestamp(100, 1)
                                                             << "backfillingStartAtOperationTime"
                                                             << Timestamp(90, 1)));
    ASSERT_THROWS_CODE(DSChangeStream::createFromBson(spec.firstElement(), expCtx),
                       AssertionException,
                       ErrorCodes::InvalidOptions);
}

TEST_F(ChangeStreamStageTestWithSession,
       BackfillingStartAtOperationTimeRejectedForNonInternalClient) {
    // 'fromRouter' is a request field, so a request that claims it but runs on a non-internal
    // (user) connection must not be treated as coming from the router.
    auto expCtx = getExpCtx();
    expCtx->setFromRouter(true);

    const BSONObj spec = BSON(DSChangeStream::kStageName
                              << BSON("startAtOperationTime" << Timestamp(100, 1)
                                                             << "backfillingStartAtOperationTime"
                                                             << Timestamp(90, 1)));
    ASSERT_THROWS_CODE(DSChangeStream::createFromBson(spec.firstElement(), expCtx),
                       AssertionException,
                       ErrorCodes::InvalidOptions);
}

TEST_F(ChangeStreamStageTestWithSession,
       BackfillingStartAtOperationTimeAcceptedDuringInternalRebuildWithSession) {
    // The router's internal rebuild is authorized regardless of the connection's client type.
    auto expCtx = getExpCtx();
    expCtx->setFromRouter(false);
    change_stream::kEndOfTransactionRebuildState(expCtx->getOperationContext()).rebuildInProgress =
        true;

    const BSONObj spec = BSON(DSChangeStream::kStageName
                              << BSON("startAtOperationTime" << Timestamp(100, 1)
                                                             << "backfillingStartAtOperationTime"
                                                             << Timestamp(90, 1)));
    ASSERT_DOES_NOT_THROW(DSChangeStream::createFromBson(spec.firstElement(), expCtx));
}

TEST_F(ChangeStreamStageTest, BackfillingStartAtOperationTimeAcceptedDuringInternalRebuild) {
    // The router's own internal rebuild of a change stream is authorized to set the internal
    // backfilling start point even though the command did not come from the router.
    auto expCtx = getExpCtx();
    expCtx->setFromRouter(false);
    change_stream::kEndOfTransactionRebuildState(expCtx->getOperationContext()).rebuildInProgress =
        true;

    const BSONObj spec = BSON(DSChangeStream::kStageName
                              << BSON("startAtOperationTime" << Timestamp(100, 1)
                                                             << "backfillingStartAtOperationTime"
                                                             << Timestamp(90, 1)));
    ASSERT_DOES_NOT_THROW(DSChangeStream::createFromBson(spec.firstElement(), expCtx));
}

TEST_F(ChangeStreamStageTest, BackfillingStartAtOperationTimeLaterThanResumePointRejected) {
    // The internal backfilling start point must not be later than the resume point: the scan would
    // start after the resume point and silently skip the events in between.
    auto expCtx = getExpCtx();
    expCtx->setFromRouter(true);

    const BSONObj spec = BSON(DSChangeStream::kStageName
                              << BSON("startAtOperationTime" << Timestamp(100, 1)
                                                             << "backfillingStartAtOperationTime"
                                                             << Timestamp(110, 1)));
    ASSERT_THROWS_CODE(DSChangeStream::createFromBson(spec.firstElement(), expCtx),
                       AssertionException,
                       ErrorCodes::InvalidOptions);
}

TEST_F(ChangeStreamStageTest, BackfillingStartAtOperationTimeAtResumePointAccepted) {
    // A backfilling start point exactly at the resume point is a no-op scan start and is accepted.
    auto expCtx = getExpCtx();
    expCtx->setFromRouter(true);

    const BSONObj spec = BSON(DSChangeStream::kStageName
                              << BSON("startAtOperationTime" << Timestamp(100, 1)
                                                             << "backfillingStartAtOperationTime"
                                                             << Timestamp(100, 1)));
    ASSERT_DOES_NOT_THROW(DSChangeStream::createFromBson(spec.firstElement(), expCtx));
}

TEST_F(ChangeStreamStageTest, ShowEndOfTransactionGating) {
    // We must enable the feature flags for v2 change streams and install the required v2 mock.
    unittest::ServerParameterGuard changeStreamReaderV2Enabler("featureFlagChangeStreamReaderV2",
                                                               true);
    unittest::ServerParameterGuard preciseShardTargetingEnabler(
        "featureFlagChangeStreamPreciseShardTargeting", true);

    ScopedChangeStreamReaderBuilderMock readerBuilder(
        std::make_unique<ChangeStreamReaderBuilderMock>(
            [](OperationContext* opCtx, const ChangeStream& changeStream) { return nullptr; },
            [](OperationContext* opCtx, const ChangeStream& changeStream) { return BSONObj(); },
            [](OperationContext* opCtx, const ChangeStream& changeStream) {
                return std::set<std::string>{
                    "moveChunk", "namespacePlacementChanged", "movePrimary"};
            }));

    auto makeSpec = [](std::string_view mode, std::string_view version) {
        return BSON(DSChangeStream::kStageName
                    << BSON("showEndOfTransaction" << mode << "version" << version));
    };

    auto expCtx = getExpCtx();
    for (auto inRouter : {true, false}) {
        expCtx->setInRouter(inRouter);

        // With the feature flag disabled, a value other than 'off' is rejected, while 'off' and an
        // unset option are accepted.
        {
            unittest::ServerParameterGuard flagGuard(
                "featureFlagEndOfTransactionChangeEventSynthesis", false);
            for (auto version : {"v1"sv, "v2"sv}) {
                for (auto option : {"whenAvailable"sv, "required"sv}) {
                    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;

                    auto spec = makeSpec(option, version);
                    ASSERT_THROWS_CODE(DSChangeStream::createFromBson(spec.firstElement(), expCtx),
                                       DBException,
                                       ErrorCodes::InvalidOptions);
                }

                {
                    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;

                    auto offSpec = makeSpec("off"sv, version);
                    ASSERT_DOES_NOT_THROW(
                        DSChangeStream::createFromBson(offSpec.firstElement(), expCtx));
                }

                {
                    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;

                    auto unsetSpec = BSON(DSChangeStream::kStageName << BSONObj());
                    ASSERT_DOES_NOT_THROW(
                        DSChangeStream::createFromBson(unsetSpec.firstElement(), expCtx));
                }
            }
        }

        // With the feature flag enabled, all values are accepted.
        {
            unittest::ServerParameterGuard flagGuard(
                "featureFlagEndOfTransactionChangeEventSynthesis", true);
            for (auto version : {"v1"sv, "v2"sv}) {
                for (auto option : {"whenAvailable"sv, "required"sv}) {
                    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;

                    auto spec = makeSpec(option, version);
                    if (version == "v1"sv && inRouter) {
                        // On a router, the v2 change stream reader is required.
                        ASSERT_THROWS_CODE(
                            DSChangeStream::createFromBson(spec.firstElement(), expCtx),
                            DBException,
                            ErrorCodes::InvalidOptions);
                    } else {
                        ASSERT_DOES_NOT_THROW(
                            DSChangeStream::createFromBson(spec.firstElement(), expCtx));
                    }
                }

                {
                    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;

                    auto offSpec = makeSpec("off"sv, version);
                    ASSERT_DOES_NOT_THROW(
                        DSChangeStream::createFromBson(offSpec.firstElement(), expCtx));
                }

                {
                    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;

                    auto unsetSpec = BSON(DSChangeStream::kStageName << BSONObj());
                    ASSERT_DOES_NOT_THROW(
                        DSChangeStream::createFromBson(unsetSpec.firstElement(), expCtx));
                }
            }
        }
    }
}

// Tests that the 'showErrorsAsEvents' option is accepted when the feature flag is enabled and
// rejected when it is disabled.
TEST_F(ChangeStreamStageTest, ShowErrorsAsEventsOptionGatedByFeatureFlag) {
    auto spec = BSON("$changeStream" << BSON("showErrorsAsEvents" << true));

    // With the feature flag disabled, the option is rejected.
    {
        unittest::ServerParameterGuard flagDisabler("featureFlagChangeStreamEmitErrorEvents",
                                                    false);
        ASSERT_THROWS_CODE(DSChangeStream::createFromBson(spec.firstElement(), getExpCtx()),
                           AssertionException,
                           ErrorCodes::QueryFeatureNotAllowed);
    }

    // With the feature flag enabled, the option is accepted.
    {
        unittest::ServerParameterGuard flagEnabler("featureFlagChangeStreamEmitErrorEvents", true);
        auto pipeline = DSChangeStream::createFromBson(spec.firstElement(), getExpCtx());
        ASSERT_FALSE(pipeline.empty());
    }
}

TEST_F(ChangeStreamStageTest, DocumentSourceChangeStreamTransformParseInvalidSupportedEvents) {
    auto expCtx = getExpCtx();
    expCtx->setForPerShardCursor(true);

    for (const auto& supportedEvents : {
             BSON_ARRAY("singleEvent" << "singleEvent"),
             BSON_ARRAY("a" << "b"
                            << "c"
                            << "d"
                            << "a"),
             BSON_ARRAY(""),  //< Test invalid name.
             BSON_ARRAY("a" << "b"
                            << ""),
         }) {
        BSONObj spec =
            BSON(DocumentSourceChangeStreamTransform::kStageName << BSON(
                     "resumeAfter"
                     << makeResumeToken(kDefaultTs, Value(), Value(), DSChangeStream::kInsertOpType)
                     << "supportedEvents" << supportedEvents));

        ASSERT_THROWS_CODE(
            DocumentSourceChangeStreamTransform::createFromBson(spec.firstElement(), getExpCtx()),
            AssertionException,
            10498500);
    }
}

TEST_F(ChangeStreamStageTest, DocumentSourceChangeStreamTransformCannotSetSupportedEventsOnRouter) {
    auto expCtx = getExpCtx();
    expCtx->setInRouter(true);

    BSONObj spec =
        BSON(DocumentSourceChangeStreamTransform::kStageName
             << BSON("resumeAfter"
                     << makeResumeToken(kDefaultTs, Value(), Value(), DSChangeStream::kInsertOpType)
                     << "supportedEvents" << BSON_ARRAY("eventType1")));

    ASSERT_THROWS_CODE(
        DocumentSourceChangeStreamTransform::createFromBson(spec.firstElement(), getExpCtx()),
        AssertionException,
        10498501);
}

TEST_F(ChangeStreamStageTest, DocumentSourceChangeStreamTransformTransformSingleSupportedEvent) {
    getExpCtx()->setForPerShardCursor(true);

    BSONObj spec =
        BSON(DocumentSourceChangeStreamTransform::kStageName
             << BSON("resumeAfter" << makeResumeToken(kDefaultTs, Value(), Value(), "eventType1"sv)
                                   << "supportedEvents" << BSON_ARRAY("eventType1")));

    BSONObj operationDescription = BSON("foo" << "bar"
                                              << "baz"
                                              << "qux"
                                              << "sub" << BSON("sub1" << true << "sub2" << false));

    auto entry =
        makeOplogEntry(OpTypeEnum::kNoop,
                       nss,
                       BSONObj(),
                       testUuid(),
                       false,
                       BSON("eventType1" << "willBeRemoved").addFields(operationDescription));

    Document expectedDoc{
        {DSChangeStream::kIdField,
         makeResumeToken(kDefaultTs, testUuid(), operationDescription, "eventType1"sv)},
        {DSChangeStream::kOperationTypeField, "eventType1"sv},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
        {DSChangeStream::kOperationDescriptionField, Document{operationDescription}}};

    auto stage =
        exec::agg::MockStage::createForTest({Document{entry.getEntry().toBSON()}}, getExpCtx());
    auto transformDS =
        DocumentSourceChangeStreamTransform::createFromBson(spec.firstElement(), getExpCtx());
    auto transformStage = exec::agg::buildStageAndStitch(transformDS, stage);

    auto next = transformStage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_DOCUMENT_EQ(next.releaseDocument(), expectedDoc);

    next = transformStage->getNext();
    ASSERT_TRUE(next.isEOF());
}

TEST_F(ChangeStreamStageTest, DocumentSourceChangeStreamTransformTransformMultipleSupportedEvents) {
    getExpCtx()->setForPerShardCursor(true);

    BSONObj spec = BSON(DocumentSourceChangeStreamTransform::kStageName
                        << BSON("resumeAfter"
                                << makeResumeToken(kDefaultTs, Value(), Value(), "eventType1"sv)
                                << "supportedEvents" << BSON_ARRAY("eventType1" << "eventType2")));

    BSONObj operationDescriptionEvent1 =
        BSON("foo" << "bar"
                   << "baz"
                   << "qux"
                   << "sub" << BSON("sub1" << true << "sub2" << false));
    BSONObj operationDescriptionEvent2 = BSON("some" << BSON("that" << "will"
                                                                    << "end"
                                                                    << "up"
                                                                    << "in"
                                                                    << "result"));

    auto entry1 = makeOplogEntry(OpTypeEnum::kNoop,
                                 nss,
                                 BSONObj(),
                                 testUuid(),
                                 false,
                                 BSON("eventType1" << BSON("will" << "be"
                                                                  << "removed"
                                                                  << "too"))
                                     .addFields(operationDescriptionEvent1));

    auto entry2 = makeOplogEntry(OpTypeEnum::kNoop,
                                 nss,
                                 BSONObj(),
                                 testUuid(),
                                 false,
                                 BSON("eventType2" << true).addFields(operationDescriptionEvent2));

    Document expectedDoc1{
        {DSChangeStream::kIdField,
         makeResumeToken(kDefaultTs, testUuid(), operationDescriptionEvent1, "eventType1"sv)},
        {DSChangeStream::kOperationTypeField, "eventType1"sv},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
        {DSChangeStream::kOperationDescriptionField, Document{operationDescriptionEvent1}}};

    Document expectedDoc2{
        {DSChangeStream::kIdField,
         makeResumeToken(kDefaultTs, testUuid(), operationDescriptionEvent2, "eventType2"sv)},
        {DSChangeStream::kOperationTypeField, "eventType2"sv},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
        {DSChangeStream::kOperationDescriptionField, Document{operationDescriptionEvent2}}};

    std::deque<exec::agg::GetNextResult> docs;
    docs.push_back(Document{entry1.getEntry().toBSON()});
    docs.push_back(Document{entry2.getEntry().toBSON()});
    docs.push_back(Document{entry1.getEntry().toBSON()});
    auto stage = exec::agg::MockStage::createForTest(std::move(docs), getExpCtx());
    auto transformDS =
        DocumentSourceChangeStreamTransform::createFromBson(spec.firstElement(), getExpCtx());
    auto transformStage = exec::agg::buildStageAndStitch(transformDS, stage);

    auto next = transformStage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_DOCUMENT_EQ(next.releaseDocument(), expectedDoc1);

    next = transformStage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_DOCUMENT_EQ(next.releaseDocument(), expectedDoc2);

    next = transformStage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_DOCUMENT_EQ(next.releaseDocument(), expectedDoc1);

    next = transformStage->getNext();
    ASSERT_TRUE(next.isEOF());
}

TEST_F(ChangeStreamStageTest,
       DocumentSourceChangeStreamTransformTransformMultipleSupportedEventsExpandedEvents) {
    getExpCtx()->setForPerShardCursor(true);

    BSONObj spec =
        BSON(DocumentSourceChangeStreamTransform::kStageName
             << BSON("resumeAfter" << makeResumeToken(kDefaultTs, Value(), Value(), "eventType1"sv)
                                   << "showExpandedEvents" << true << "supportedEvents"
                                   << BSON_ARRAY("eventType1" << "eventType2")));

    BSONObj operationDescriptionEvent1 =
        BSON("foo" << "bar"
                   << "baz"
                   << "qux"
                   << "sub" << BSON("sub1" << true << "sub2" << false));
    BSONObj operationDescriptionEvent2 = BSON("some" << BSON("that" << "will"
                                                                    << "end"
                                                                    << "up"
                                                                    << "in"
                                                                    << "result"));

    auto entry1 = makeOplogEntry(OpTypeEnum::kNoop,
                                 nss,
                                 BSONObj(),
                                 testUuid(),
                                 false,
                                 BSON("eventType1" << BSON("will" << "be"
                                                                  << "removed"
                                                                  << "too"))
                                     .addFields(operationDescriptionEvent1));

    auto entry2 = makeOplogEntry(OpTypeEnum::kNoop,
                                 nss,
                                 BSONObj(),
                                 testUuid(),
                                 false,
                                 BSON("eventType2" << true).addFields(operationDescriptionEvent2));

    Document expectedDoc1{
        {DSChangeStream::kIdField,
         makeResumeToken(kDefaultTs, testUuid(), operationDescriptionEvent1, "eventType1"sv)},
        {DSChangeStream::kOperationTypeField, "eventType1"sv},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kCollectionUuidField, testUuid()},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
        {DSChangeStream::kOperationDescriptionField, operationDescriptionEvent1}};

    Document expectedDoc2{
        {DSChangeStream::kIdField,
         makeResumeToken(kDefaultTs, testUuid(), operationDescriptionEvent2, "eventType2"sv)},
        {DSChangeStream::kOperationTypeField, "eventType2"sv},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kCollectionUuidField, testUuid()},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
        {DSChangeStream::kOperationDescriptionField, operationDescriptionEvent2}};

    std::deque<exec::agg::GetNextResult> docs;
    docs.push_back(Document{entry1.getEntry().toBSON()});
    docs.push_back(Document{entry2.getEntry().toBSON()});
    docs.push_back(Document{entry1.getEntry().toBSON()});
    auto stage = exec::agg::MockStage::createForTest(std::move(docs), getExpCtx());
    auto transformDS =
        DocumentSourceChangeStreamTransform::createFromBson(spec.firstElement(), getExpCtx());
    auto transformStage = exec::agg::buildStageAndStitch(transformDS, stage);

    auto next = transformStage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_DOCUMENT_EQ(next.releaseDocument(), expectedDoc1);

    next = transformStage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_DOCUMENT_EQ(next.releaseDocument(), expectedDoc2);

    next = transformStage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_DOCUMENT_EQ(next.releaseDocument(), expectedDoc1);

    next = transformStage->getNext();
    ASSERT_TRUE(next.isEOF());
}

DEATH_TEST_REGEX_F(ChangeStreamStageTestDeathTest,
                   DocumentSourceChangeStreamTransformTransformUnknownSupportedEvent,
                   "Tripwire assertion.*11352601") {
    getExpCtx()->setForPerShardCursor(true);

    BSONObj spec = BSON(DocumentSourceChangeStreamTransform::kStageName
                        << BSON("resumeAfter"
                                << makeResumeToken(kDefaultTs, Value(), Value(), "eventType1"sv)
                                << "supportedEvents" << BSON_ARRAY("eventType1" << "eventType2")));

    auto entry = makeOplogEntry(OpTypeEnum::kNoop,
                                nss,
                                BSONObj(),
                                testUuid(),
                                false,
                                BSON("unsupportedEventType" << BSONObj()));

    auto stage =
        exec::agg::MockStage::createForTest({Document{entry.getEntry().toBSON()}}, getExpCtx());
    auto transformDS =
        DocumentSourceChangeStreamTransform::createFromBson(spec.firstElement(), getExpCtx());
    auto transformStage = exec::agg::buildStageAndStitch(transformDS, stage);

    ASSERT_THROWS_CODE(transformStage->getNext(), AssertionException, 5052201);
}

TEST_F(ChangeStreamStageTest, TransformationShouldBeAbleToReParseSerializedStage) {
    auto expCtx = getExpCtx();

    DocumentSourceChangeStreamSpec spec;

    // Need to set version number here, because if missing, the change stream reader version will be
    // injected by the pipeline building later and then serialized. This would create a difference
    // between the serializations.
    spec.setVersion(ChangeStreamReaderVersionEnum::kV1);
    spec.setStartAtOperationTime(kDefaultTs);
    auto originalSpec = BSON("" << spec.toBSON());

    auto result = DSChangeStream::createFromBson(originalSpec.firstElement(), expCtx);

    std::vector<boost::intrusive_ptr<DocumentSource>> allStages(std::begin(result),
                                                                std::end(result));

    ASSERT_EQ(allStages.size(), 6);

    auto stage = allStages[2];
    ASSERT(dynamic_cast<DocumentSourceChangeStreamTransform*>(stage.get()));

    //
    // Serialize the stage and confirm contents.
    //
    std::vector<Value> serialization;
    stage->serializeToArray(serialization);
    ASSERT_EQ(serialization.size(), 1UL);
    ASSERT_EQ(serialization[0].getType(), BSONType::object);
    auto serializedDoc = serialization[0].getDocument();
    ASSERT_BSONOBJ_EQ(
        serializedDoc[DocumentSourceChangeStreamTransform::kStageName].getDocument().toBson(),
        originalSpec[""].Obj());

    //
    // Create a new stage from the serialization. Serialize the new stage and confirm that it is
    // equivalent to the original serialization.
    //
    auto serializedBson = serializedDoc.toBson();
    auto roundTripped = Pipeline::create(
        DSChangeStream::createFromBson(serializedBson.firstElement(), expCtx), expCtx);
    auto newSerialization = roundTripped->serialize();

    ASSERT_EQ(newSerialization.size(), 6UL);

    // DSCSTransform stage should be the third stage after DSCSOplogMatch and
    // DSCSUnwindTransactions stages.
    ASSERT_VALUE_EQ(newSerialization[2], serialization[0]);
}

TEST_F(ChangeStreamStageTest, DSCSTransformStageEmptySpecSerializeResumeAfter) {
    auto expCtx = getExpCtx();
    auto originalSpec = BSON(DSChangeStream::kStageName << BSONObj());

    // Verify that the 'initialPostBatchResumeToken' is populated while parsing.
    ASSERT(expCtx->getInitialPostBatchResumeToken().isEmpty());
    ON_BLOCK_EXIT([&expCtx] {
        // Reset for the next run.
        expCtx->setInitialPostBatchResumeToken(BSONObj());
    });

    auto result = DSChangeStream::createFromBson(originalSpec.firstElement(), expCtx);
    ASSERT(!expCtx->getInitialPostBatchResumeToken().isEmpty());

    std::vector<boost::intrusive_ptr<DocumentSource>> allStages(std::begin(result),
                                                                std::end(result));
    ASSERT_EQ(allStages.size(), 6);
    auto transformDS = allStages[2];
    ASSERT(dynamic_cast<DocumentSourceChangeStreamTransform*>(transformDS.get()));


    // Verify that an additional start point field is populated while serializing.
    std::vector<Value> serialization;
    transformDS->serializeToArray(serialization);
    ASSERT_EQ(serialization.size(), 1UL);
    ASSERT_EQ(serialization[0].getType(), BSONType::object);
    ASSERT(!serialization[0]
                .getDocument()[DocumentSourceChangeStreamTransform::kStageName]
                .getDocument()[DocumentSourceChangeStreamSpec::kStartAtOperationTimeFieldName]
                .missing());
}

TEST_F(ChangeStreamStageTest, DSCSTransformStageWithResumeTokenSerialize) {
    auto expCtx = getExpCtx();
    expCtx->setForPerShardCursor(true);

    DocumentSourceChangeStreamSpec spec;
    spec.setResumeAfter(ResumeToken::parse(
        makeResumeToken(kDefaultTs, testUuid(), Value(), DSChangeStream::kDropCollectionOpType)));
    auto originalSpec = BSON("" << spec.toBSON());

    // Verify that the 'initialPostBatchResumeToken' is populated while parsing.
    ASSERT(expCtx->getInitialPostBatchResumeToken().isEmpty());
    ON_BLOCK_EXIT([&expCtx] {
        // Reset for the next run.
        expCtx->setInitialPostBatchResumeToken(BSONObj());
    });

    auto stage =
        DocumentSourceChangeStreamTransform::createFromBson(originalSpec.firstElement(), expCtx);
    ASSERT(!expCtx->getInitialPostBatchResumeToken().isEmpty());

    std::vector<Value> serialization;
    stage->serializeToArray(serialization);
    ASSERT_EQ(serialization.size(), 1UL);
    ASSERT_EQ(serialization[0].getType(), BSONType::object);
    ASSERT_BSONOBJ_EQ(serialization[0]
                          .getDocument()[DocumentSourceChangeStreamTransform::kStageName]
                          .getDocument()
                          .toBson(),
                      originalSpec[""].Obj());
}

template <typename Stage, typename StageSpec>
void validateDocumentSourceStageSerialization(
    StageSpec spec, BSONObj specAsBSON, const boost::intrusive_ptr<ExpressionContext>& expCtx) {
    auto stage = Stage::createFromBson(specAsBSON.firstElement(), expCtx);
    std::vector<Value> serialization;
    stage->serializeToArray(serialization);

    ASSERT_EQ(serialization.size(), 1UL);
    ASSERT_EQ(serialization[0].getType(), BSONType::object);
    ASSERT_BSONOBJ_EQ(serialization[0].getDocument().toBson(),
                      BSON(Stage::kStageName << spec.toBSON()));
}

std::pair<DocumentSourceChangeStreamInjectControlEventsSpec, BSONObj>
buildControlEventsSpecFromBSON(const BSONObj& actions) {
    DocumentSourceChangeStreamInjectControlEventsSpec spec;
    spec.setActions(actions);
    return std::make_pair(spec, BSON("" << spec.toBSON()));
}

TEST_F(ChangeStreamStageTest, DSCSInjectControlEventsStageSerialization) {
    // No actions specified.
    {
        auto [spec, stageSpecAsBSON] = buildControlEventsSpecFromBSON(BSONObj());
        validateDocumentSourceStageSerialization<DocumentSourceChangeStreamInjectControlEvents>(
            std::move(spec), stageSpecAsBSON, getExpCtx());
    }

    // Test some valid actions.
    {
        auto [spec, stageSpecAsBSON] =
            buildControlEventsSpecFromBSON(BSON("event1" << "transformToControlEvent"
                                                         << "event2"
                                                         << "injectControlEvent"));
        validateDocumentSourceStageSerialization<DocumentSourceChangeStreamInjectControlEvents>(
            std::move(spec), stageSpecAsBSON, getExpCtx());
    }

    // Test serializing for explain.
    {
        auto actions = BSON("event1" << "transformToControlEvent"
                                     << "event2"
                                     << "injectControlEvent");
        auto [spec, stageSpecAsBSON] = buildControlEventsSpecFromBSON(actions);
        auto stage = DocumentSourceChangeStreamInjectControlEvents::createFromBson(
            stageSpecAsBSON.firstElement(), getExpCtx());
        std::vector<Value> serialization;
        query_shape::SerializationOptions options;
        options.verbosity = ExplainOptions::Verbosity::kQueryPlanner;
        stage->serializeToArray(serialization, options);

        ASSERT_EQ(serialization.size(), 1UL);
        ASSERT_EQ(serialization[0].getType(), BSONType::object);

        ASSERT_BSONOBJ_EQ(serialization[0].getDocument().toBson(),
                          BSON("$changeStream"
                               << BSON("stage"
                                       << DocumentSourceChangeStreamInjectControlEvents::kStageName
                                       << "actions" << actions)));
    }
}

DEATH_TEST_REGEX_F(ChangeStreamStageTestDeathTest,
                   DSCSInjectControlEventsStageSerializationInvalidInputType,
                   "Tripwire assertion.*10384001") {
    // Test invalid top-level BSON type.
    auto [spec, stageSpecAsBSON] = buildControlEventsSpecFromBSON(BSON_ARRAY(1));
    ASSERT_THROWS_CODE(
        validateDocumentSourceStageSerialization<DocumentSourceChangeStreamInjectControlEvents>(
            std::move(spec), stageSpecAsBSON, getExpCtx()),
        AssertionException,
        10384001);
}

DEATH_TEST_REGEX_F(ChangeStreamStageTestDeathTest,
                   DSCSInjectControlEventsStageSerializationInvalidActionInputs,
                   "Tripwire assertion.*10384001") {
    // Test invalid actions types.
    {
        for (const BSONObj& value : {BSON("" << 1234), BSON("" << true), BSONObj()}) {
            auto [spec, stageSpecAsBSON] =
                buildControlEventsSpecFromBSON(BSON("event" << value.firstElement()));
            ASSERT_THROWS_CODE(validateDocumentSourceStageSerialization<
                                   DocumentSourceChangeStreamInjectControlEvents>(
                                   std::move(spec), stageSpecAsBSON, getExpCtx()),
                               AssertionException,
                               10384001);
        }
    }

    // Test invalid actions values.
    {
        for (std::string_view value : {"", " ", "foo", "dum dee dum", "INJECTCONTROLEVENT"}) {
            auto [spec, stageSpecAsBSON] = buildControlEventsSpecFromBSON(BSON("event" << value));
            ASSERT_THROWS_CODE(validateDocumentSourceStageSerialization<
                                   DocumentSourceChangeStreamInjectControlEvents>(
                                   std::move(spec), stageSpecAsBSON, getExpCtx()),
                               AssertionException,
                               10384001);
        }
    }
}

DEATH_TEST_REGEX_F(ChangeStreamStageTestDeathTest,
                   DSCSInjectControlEventsStageSerializationDuplicateEvents,
                   "Tripwire assertion.*10384002") {
    // Test duplicate events in spec.
    auto [spec, stageSpecAsBSON] =
        buildControlEventsSpecFromBSON(BSON("event1" << "injectControlEvent"
                                                     << "event1"
                                                     << "transformToControlEvent"));
    ASSERT_THROWS_CODE(
        validateDocumentSourceStageSerialization<DocumentSourceChangeStreamInjectControlEvents>(
            std::move(spec), stageSpecAsBSON, getExpCtx()),
        AssertionException,
        10384002);
}

TEST_F(ChangeStreamStageTest, InjectControlEventsHandlesNonMatchingInputsCorrectly) {
    auto expCtx = getExpCtx();

    const BSONObj doc1 = BSON("operationType" << "test1"
                                              << "foo"
                                              << "bar");
    const BSONObj doc2 = BSON("operationType" << "test2"
                                              << "test"
                                              << "value");

    // Test the control events stage with different configurations.
    for (const BSONObj& config : {
             BSONObj(),
             BSON("eventType1" << "injectControlEvent"
                               << "eventType2"
                               << "transformToControlEvent"),
         }) {
        auto [_, stageSpecAsBSON] = buildControlEventsSpecFromBSON(config);

        auto injectControlEvents = DocumentSourceChangeStreamInjectControlEvents::createFromBson(
            stageSpecAsBSON.firstElement(), expCtx);

        std::deque<DocumentSource::GetNextResult> inputDocs = {
            DocumentSource::GetNextResult::makePauseExecution(),
            Document::fromBsonWithMetaData(doc1),
            DocumentSource::GetNextResult::makePauseExecution(),
            Document::fromBsonWithMetaData(doc2),
            DocumentSource::GetNextResult::makeEOF(),
        };

        auto stage = exec::agg::MockStage::createForTest(inputDocs, expCtx);
        auto injectControlEventsStage = exec::agg::buildStageAndStitch(injectControlEvents, stage);

        auto next = injectControlEventsStage->getNext();
        ASSERT_TRUE(next.isPaused());

        next = injectControlEventsStage->getNext();
        ASSERT_TRUE(next.isAdvanced());
        ASSERT_DOCUMENT_EQ(Document::fromBsonWithMetaData(doc1), next.getDocument());

        next = injectControlEventsStage->getNext();
        ASSERT_TRUE(next.isPaused());

        next = injectControlEventsStage->getNext();
        ASSERT_TRUE(next.isAdvanced());
        ASSERT_DOCUMENT_EQ(Document::fromBsonWithMetaData(doc2), next.getDocument());

        next = injectControlEventsStage->getNext();
        ASSERT_TRUE(next.isEOF());
    }
}

TEST_F(ChangeStreamStageTest, InjectControlEventsHandlesMatchingInputsCorrectly) {
    auto expCtx = getExpCtx();

    auto [_, stageSpecAsBSON] =
        buildControlEventsSpecFromBSON(BSON("eventType1" << "injectControlEvent"
                                                         << "eventType2"
                                                         << "transformToControlEvent"));

    auto injectControlEvents = DocumentSourceChangeStreamInjectControlEvents::createFromBson(
        stageSpecAsBSON.firstElement(), expCtx);

    BSONObj doc1 = BSON("operationType" << "test1"
                                        << "foo"
                                        << "bar");
    BSONObj doc2 = BSON("operationType" << "test2"
                                        << "test"
                                        << "value");
    BSONObj doc3 = BSON("operationType" << "test3"
                                        << "baz"
                                        << "qux");
    BSONObj ctrl1 = BSON("operationType" << "eventType1"
                                         << "value" << 1234);
    BSONObj ctrl2 = BSON("operationType" << "eventType2"
                                         << "value"
                                         << "test");
    BSONObj ctrl3 = BSON("operationType" << "eventType1"
                                         << "value" << BSONObj());

    std::deque<DocumentSource::GetNextResult> inputDocs = {
        DocumentSource::GetNextResult::makePauseExecution(),
        Document::fromBsonWithMetaData(doc1),
        Document::fromBsonWithMetaData(ctrl1),
        DocumentSource::GetNextResult::makePauseExecution(),
        Document::fromBsonWithMetaData(doc2),
        Document::fromBsonWithMetaData(ctrl2),
        Document::fromBsonWithMetaData(doc3),
        Document::fromBsonWithMetaData(ctrl3),
        DocumentSource::GetNextResult::makeEOF(),
    };

    auto stage = exec::agg::MockStage::createForTest(inputDocs, expCtx);
    auto injectControlEventsStage = exec::agg::buildStageAndStitch(injectControlEvents, stage);

    auto next = injectControlEventsStage->getNext();
    ASSERT_TRUE(next.isPaused());

    next = injectControlEventsStage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_DOCUMENT_EQ(Document::fromBsonWithMetaData(doc1), next.getDocument());

    // This document leads to injecting a follow-up control event.
    next = injectControlEventsStage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_DOCUMENT_EQ(Document::fromBsonWithMetaData(ctrl1), next.getDocument());

    // The injected control event.
    next = injectControlEventsStage->getNext();
    ASSERT_TRUE(next.isAdvancedControlDocument());
    ASSERT_DOCUMENT_EQ(Document::fromBsonWithMetaData(ctrl1), next.getDocument());

    next = injectControlEventsStage->getNext();
    ASSERT_TRUE(next.isPaused());

    next = injectControlEventsStage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_DOCUMENT_EQ(Document::fromBsonWithMetaData(doc2), next.getDocument());

    // This document gets transformed into a control event.
    next = injectControlEventsStage->getNext();
    ASSERT_TRUE(next.isAdvancedControlDocument());
    ASSERT_DOCUMENT_EQ(Document::fromBsonWithMetaData(ctrl2), next.getDocument());

    next = injectControlEventsStage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_DOCUMENT_EQ(Document::fromBsonWithMetaData(doc3), next.getDocument());

    // This document leads to injecting a follow-up control event.
    next = injectControlEventsStage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_DOCUMENT_EQ(Document::fromBsonWithMetaData(ctrl3), next.getDocument());

    // The injected control event.
    next = injectControlEventsStage->getNext();
    ASSERT_TRUE(next.isAdvancedControlDocument());
    ASSERT_DOCUMENT_EQ(Document::fromBsonWithMetaData(ctrl3), next.getDocument());

    next = injectControlEventsStage->getNext();
    ASSERT_TRUE(next.isEOF());
}

TEST_F(ChangeStreamStageTest, InjectControlEventsProduceTopologyCategory) {
    using Type = DocumentMetadataFields::ChangeStreamControlEventType;
    auto expCtx = getExpCtx();

    auto [_, stageSpecAsBSON] =
        buildControlEventsSpecFromBSON(BSON("eventType1" << "transformToControlEvent"));

    auto injectControlEvents = DocumentSourceChangeStreamInjectControlEvents::createFromBson(
        stageSpecAsBSON.firstElement(), expCtx);

    std::deque<DocumentSource::GetNextResult> inputDocs = {
        Document::fromBsonWithMetaData(BSON("operationType" << "eventType1")),
        DocumentSource::GetNextResult::makeEOF(),
    };

    auto stage = exec::agg::MockStage::createForTest(inputDocs, expCtx);
    auto injectControlEventsStage = exec::agg::buildStageAndStitch(injectControlEvents, stage);

    auto next = injectControlEventsStage->getNext();
    ASSERT_TRUE(next.isAdvancedControlDocument());
    ASSERT_TRUE(next.getDocument().metadata().isChangeStreamControlEvent());
    ASSERT_EQ(Type::kTopology, next.getDocument().metadata().getChangeStreamControlEventType());

    ASSERT_TRUE(injectControlEventsStage->getNext().isEOF());
}

// Test that a change stream control event is returned unmodified by a $match stage.
TEST_F(ChangeStreamStageTest, ControlEventsAreReturnedByMatchStageUnmodified) {
    auto expCtx = getExpCtx();

    // Create a control event that does not the $match expression.
    BSONObj bson = BSON("some" << "value");
    MutableDocument doc(Document{bson});
    doc.metadata().setChangeStreamControlEvent(
        DocumentMetadataFields::ChangeStreamControlEventType::kTopology);

    std::deque<DocumentSource::GetNextResult> inputDocs = {
        exec::agg::GetNextResult::makeAdvancedControlDocument(doc.freeze()),
    };

    auto stage = exec::agg::MockStage::createForTest(inputDocs, expCtx);

    auto match = DocumentSourceMatch::create(BSON("foo" << "bar"), expCtx);
    auto matchStage = exec::agg::buildStageAndStitch(match, stage);

    auto result = matchStage->getNext();
    ASSERT_TRUE(result.isAdvancedControlDocument());
    ASSERT_BSONOBJ_EQ(bson, result.getDocument().toBson());

    result = matchStage->getNext();
    ASSERT_TRUE(result.isEOF());
}

// Test that a change stream control event is returned unmodified by a $project stage.
TEST_F(ChangeStreamStageTest, ControlEventsAreReturnedByProjectStageUnmodified) {
    auto expCtx = getExpCtx();

    // Create a control event that does not the $match expression.
    BSONObj bson = BSON("some" << "value");
    MutableDocument doc(Document{bson});
    doc.metadata().setChangeStreamControlEvent(
        DocumentMetadataFields::ChangeStreamControlEventType::kTopology);

    std::deque<DocumentSource::GetNextResult> inputDocs = {
        exec::agg::GetNextResult::makeAdvancedControlDocument(doc.freeze()),
    };

    // Test exclusion and inclusion projections.
    for (int projectType : {0, 1}) {
        auto stage = exec::agg::MockStage::createForTest(inputDocs, expCtx);

        auto project =
            DocumentSourceProject::create(BSON("foo" << projectType), expCtx, "$project"sv);
        auto projectStage = exec::agg::buildStageAndStitch(project, stage);

        auto result = projectStage->getNext();
        ASSERT_TRUE(result.isAdvancedControlDocument());
        ASSERT_BSONOBJ_EQ(bson, result.getDocument().toBson());

        result = projectStage->getNext();
        ASSERT_TRUE(result.isEOF());
    }
}

// Test the control events mapping for a v2 change stream reader.
TEST_F(ChangeStreamStageTest, InjectControlEventsBuildForDataShard) {
    unittest::ServerParameterGuard preciseShardTargetingEnabler(
        "featureFlagChangeStreamPreciseShardTargeting", true);
    unittest::ServerParameterGuard changeStreamReaderV2Enabler("featureFlagChangeStreamReaderV2",
                                                               true);

    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;
    ScopedChangeStreamReaderBuilderMock readerBuilder(
        std::make_unique<ChangeStreamReaderBuilderMock>(
            [](OperationContext* opCtx, const ChangeStream& changeStream) { return nullptr; },
            [](OperationContext* opCtx, const ChangeStream& changeStream) { return BSONObj(); },
            [](OperationContext* opCtx, const ChangeStream& changeStream) {
                return std::set<std::string>{
                    "moveChunk", "namespacePlacementChanged", "movePrimary"};
            }));

    const std::vector<BSONObj> rawPipeline = {
        BSON("$changeStream" << BSON("version" << "v2")),
    };

    auto pipeline = buildTestPipelineForCollection(rawPipeline);

    auto injectControlEvents =
        getStageFromPipeline<DocumentSourceChangeStreamInjectControlEvents>(pipeline.get());
    ASSERT_NE(nullptr, injectControlEvents);

    const auto& actionsMap = injectControlEvents->getActionsMap_forTest();
    ASSERT_EQ(actionsMap.at("moveChunk"),
              DocumentSourceChangeStreamInjectControlEvents::Action::kTransformToControlEvent);
    ASSERT_EQ(actionsMap.at("movePrimary"),
              DocumentSourceChangeStreamInjectControlEvents::Action::kTransformToControlEvent);
    ASSERT_EQ(actionsMap.at("movePrimary"),
              DocumentSourceChangeStreamInjectControlEvents::Action::kTransformToControlEvent);
    ASSERT_FALSE(actionsMap.contains("foo"));
}

// Test the control events for a v2 change stream reader.
TEST_F(ChangeStreamStageTest, InjectControlEventsBuildForDataShardShowSystemEvents) {
    unittest::ServerParameterGuard preciseShardTargetingEnabler(
        "featureFlagChangeStreamPreciseShardTargeting", true);
    unittest::ServerParameterGuard changeStreamReaderV2Enabler("featureFlagChangeStreamReaderV2",
                                                               true);

    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;
    ScopedChangeStreamReaderBuilderMock readerBuilder(
        std::make_unique<ChangeStreamReaderBuilderMock>(
            [](OperationContext* opCtx, const ChangeStream& changeStream) { return nullptr; },
            [](OperationContext* opCtx, const ChangeStream& changeStream) { return BSONObj(); },
            [](OperationContext* opCtx, const ChangeStream& changeStream) {
                return std::set<std::string>{
                    "moveChunk", "namespacePlacementChanged", "movePrimary"};
            }));

    const std::vector<BSONObj> rawPipeline = {
        BSON("$changeStream" << BSON("showSystemEvents" << true << "version" << "v2")),
    };

    auto pipeline = buildTestPipelineForCollection(rawPipeline);

    auto injectControlEvents =
        getStageFromPipeline<DocumentSourceChangeStreamInjectControlEvents>(pipeline.get());
    ASSERT_NE(nullptr, injectControlEvents);

    const auto& actionsMap = injectControlEvents->getActionsMap_forTest();
    ASSERT_EQ(actionsMap.at("moveChunk"),
              DocumentSourceChangeStreamInjectControlEvents::Action::kInjectControlEvent);
    ASSERT_EQ(actionsMap.at("movePrimary"),
              DocumentSourceChangeStreamInjectControlEvents::Action::kTransformToControlEvent);
    ASSERT_EQ(actionsMap.at("movePrimary"),
              DocumentSourceChangeStreamInjectControlEvents::Action::kTransformToControlEvent);
    ASSERT_FALSE(actionsMap.contains("foo"));
}

// A user document that happens to carry a placement 'operationType' inside its payload (here in
// 'fullDocument') is an ordinary insert event at the top level and must not be turned into a
// control event. The stage keys on the top-level 'operationType' produced by the transform, not on
// fields nested inside the event.
TEST_F(ChangeStreamStageTest,
       InjectControlEventsDoesNotConvertUserEventWithPlacementOperationType) {
    auto expCtx = getExpCtx();

    auto [_, stageSpecAsBSON] =
        buildControlEventsSpecFromBSON(BSON("moveChunk" << "transformToControlEvent"));

    auto injectControlEvents = DocumentSourceChangeStreamInjectControlEvents::createFromBson(
        stageSpecAsBSON.firstElement(), expCtx);

    const BSONObj userInsert =
        BSON("operationType" << "insert" << "fullDocument"
                             << BSON("_id" << 1 << "operationType" << "moveChunk"));

    std::deque<DocumentSource::GetNextResult> inputDocs = {
        Document::fromBsonWithMetaData(userInsert),
        DocumentSource::GetNextResult::makeEOF(),
    };

    auto stage = exec::agg::MockStage::createForTest(inputDocs, expCtx);
    auto injectControlEventsStage = exec::agg::buildStageAndStitch(injectControlEvents, stage);

    auto next = injectControlEventsStage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_FALSE(next.isAdvancedControlDocument());
    ASSERT_FALSE(next.getDocument().metadata().isChangeStreamControlEvent());
    ASSERT_DOCUMENT_EQ(Document::fromBsonWithMetaData(userInsert), next.getDocument());

    ASSERT_TRUE(injectControlEventsStage->getNext().isEOF());
}

// A placement-change event whose token sorts before the stream's resume point must still reach the
// router as a control event. The InjectControlEvents stage runs before CheckResumability, so the
// raw event is converted first and CheckResumability's control-event pass-through delivers it. An
// ordinary event before the resume point is still swallowed.
TEST_F(ChangeStreamStageTest, InjectControlEventsDeliversPlacementControlEventBeforeResumePoint) {
    auto expCtx = getExpCtx();

    const Timestamp resumeTs(200, 1);
    const Timestamp backfillFrom(50, 1);

    // Resume token T0 and a backfilling start point below the events, so the scan may produce
    // events that sort before T0.
    ResumeTokenData tokenFromClient{
        resumeTs, 0, 0, testConstUuid, Value(Document{{"_id"sv, "t0"sv}})};
    DocumentSourceChangeStreamSpec spec;
    spec.setStartAfter(ResumeToken(tokenFromClient));
    spec.setBackfillingStartAtOperationTime(backfillFrom);
    expCtx->setChangeStreamSpec(spec);

    // The placement event, whose token sorts before T0.
    const ResumeTokenData placementToken{
        Timestamp(100, 1), 0, 0, testConstUuid, Value(Document{{"_id"sv, "placement"sv}})};
    MutableDocument placementEvent(
        Document{BSON("operationType" << "moveChunk" << "foo" << "bar")});
    placementEvent.metadata().setSortKey(Value(ResumeToken(placementToken).toDocument()),
                                         /* isSingleElementKey = */ true);

    // An ordinary event, also before T0, which CheckResumability must still swallow.
    const ResumeTokenData insertToken{
        Timestamp(150, 1), 0, 0, testConstUuid, Value(Document{{"_id"sv, "insert"sv}})};
    MutableDocument insertEvent(Document{BSON("operationType" << "insert")});
    insertEvent.metadata().setSortKey(Value(ResumeToken(insertToken).toDocument()),
                                      /* isSingleElementKey = */ true);

    auto [_, stageSpecAsBSON] =
        buildControlEventsSpecFromBSON(BSON("moveChunk" << "transformToControlEvent"));
    auto injectControlEvents = DocumentSourceChangeStreamInjectControlEvents::createFromBson(
        stageSpecAsBSON.firstElement(), expCtx);
    auto checkResumability = DocumentSourceChangeStreamCheckResumability::create(expCtx, spec);

    std::deque<DocumentSource::GetNextResult> inputDocs = {
        placementEvent.freeze(),
        insertEvent.freeze(),
        DocumentSource::GetNextResult::makeEOF(),
    };

    auto source = exec::agg::MockStage::createForTest(inputDocs, expCtx);
    auto injectStage = exec::agg::buildStageAndStitch(injectControlEvents, source);
    auto checkStage = exec::agg::buildStageAndStitch(checkResumability, injectStage);

    // The placement event is converted into a topology control event and passes through
    // CheckResumability even though its token sorts before T0.
    auto next = checkStage->getNext();
    ASSERT_TRUE(next.isAdvancedControlDocument());
    ASSERT_TRUE(next.getDocument().metadata().isChangeStreamControlEvent());
    ASSERT_EQ(DocumentMetadataFields::ChangeStreamControlEventType::kTopology,
              next.getDocument().metadata().getChangeStreamControlEventType());
    ASSERT_EQ("moveChunk", next.getDocument()["operationType"].getString());

    // The ordinary event before the resume point is swallowed, and the stream then ends.
    ASSERT_TRUE(checkStage->getNext().isEOF());
}

TEST_F(ChangeStreamStageTest, DSCSOplogMatchStageSerialization) {
    auto expCtx = getExpCtx();

    DocumentSourceChangeStreamOplogMatchSpec spec;
    auto dummyFilter = BSON("a" << 1);
    spec.setFilter(dummyFilter);
    auto stageSpecAsBSON = BSON("" << spec.toBSON());

    validateDocumentSourceStageSerialization<DocumentSourceChangeStreamOplogMatch>(
        std::move(spec), stageSpecAsBSON, expCtx);
}

TEST_F(ChangeStreamStageTest, DSCSUnwindTransactionStageSerialization) {
    auto expCtx = getExpCtx();

    auto filter = BSON("ns" << BSON("$regex" << "^db\\.coll$"));
    DocumentSourceChangeStreamUnwindTransactionSpec spec{std::move(filter)};
    auto stageSpecAsBSON = BSON("" << spec.toBSON());

    validateDocumentSourceStageSerialization<DocumentSourceChangeStreamUnwindTransaction>(
        std::move(spec), stageSpecAsBSON, expCtx);
}

TEST_F(ChangeStreamStageTest, DSCSCheckInvalidateStageSerialization) {
    auto expCtx = getExpCtx();

    DocumentSourceChangeStreamCheckInvalidateSpec spec;
    spec.setStartAfterInvalidate(
        ResumeToken::parse(makeResumeToken(kDefaultTs,
                                           testUuid(),
                                           Value(),
                                           DSChangeStream::kDropCollectionOpType,
                                           ResumeTokenData::FromInvalidate::kFromInvalidate)));
    spec.setResumePoint(ResumeToken::parse(
        makeResumeToken(Timestamp(200, 3), testUuid(), Value(), DSChangeStream::kInsertOpType)));
    auto stageSpecAsBSON = BSON("" << spec.toBSON());

    validateDocumentSourceStageSerialization<DocumentSourceChangeStreamCheckInvalidate>(
        std::move(spec), stageSpecAsBSON, expCtx);
}

TEST_F(ChangeStreamStageTest, DSCSCheckInvalidateResumePointCarriedOnlyForBackfill) {
    auto expCtx = getExpCtx();
    const Timestamp resumeTs(150, 7);
    auto resumeToken = ResumeToken::parse(
        makeResumeToken(resumeTs, testUuid(), Value(), DSChangeStream::kInsertOpType));

    DocumentSourceChangeStreamSpec spec;
    spec.setResumeAfter(resumeToken);

    // A stream that scans from its resume point does not carry a resume point.
    auto normalSource = DocumentSourceChangeStreamCheckInvalidate::create(expCtx, spec);
    DocumentSourceChangeStreamCheckInvalidateSpec emptySpec;
    ASSERT_BSONOBJ_EQ(
        normalSource->serialize().getDocument().toBson().firstElement().embeddedObject(),
        emptySpec.toBSON());

    // A stream rebuilt for an end-of-transaction lookback scans from an earlier point, so it
    // carries the resume point.
    spec.setBackfillingStartAtOperationTime(Timestamp(100, 1));
    auto rebuiltSource = DocumentSourceChangeStreamCheckInvalidate::create(expCtx, spec);
    DocumentSourceChangeStreamCheckInvalidateSpec expectedSpec;
    expectedSpec.setResumePoint(resumeToken);
    ASSERT_BSONOBJ_EQ(
        rebuiltSource->serialize().getDocument().toBson().firstElement().embeddedObject(),
        expectedSpec.toBSON());
}

// An event token at 'ts' with a trivial document key.
ResumeToken makeEventToken(Timestamp ts) {
    return ResumeToken(ResumeTokenData{ts,
                                       ResumeTokenData::kDefaultTokenVersion,
                                       /*txnOpIndex=*/0,
                                       /*uuid=*/boost::none,
                                       /*eventIdentifier=*/Value(Document{{"_id", 1}}),
                                       ResumeTokenData::kNotFromInvalidate,
                                       ResumeTokenData::kEventToken});
}

/**
 * An event whose clusterTime is older than the start point is only expected for a stream the router
 * rebuilt for an end-of-transaction lookback, which marks the spec with
 * 'backfillingStartAtOperationTime'. Without that marker, the resumability stage trips the
 * assertion when it compares such an event against the resume point.
 */
DEATH_TEST_REGEX_F(ChangeStreamStageTestDeathTest,
                   AssertsOnEarlierClusterTimeWithoutBackfilling,
                   "Tripwire assertion.*13679800") {
    const auto clientToken = makeEventToken(Timestamp(100, 1));
    const auto earlierToken = makeEventToken(Timestamp(50, 1));

    // The scan produced an ordinary event that sorts before the client's resume point.
    MutableDocument event;
    event.addField("_id", Value(earlierToken.toDocument()));
    event.metadata().setSortKey(Value(earlierToken.toDocument()), /*isSingleElementKey=*/true);

    auto source = exec::agg::MockStage::createForTest(
        std::deque<exec::agg::GetNextResult>{event.freeze()}, getExpCtx());

    DocumentSourceChangeStreamSpec spec;
    spec.setResumeAfter(clientToken);
    auto resumabilityDS = DocumentSourceChangeStreamCheckResumability::create(getExpCtx(), spec);
    auto stage = exec::agg::buildStageAndStitch(resumabilityDS, source);

    ASSERT_THROWS_CODE(stage->getNext(), AssertionException, 13679800);
}

TEST_F(ChangeStreamStageTest, DSCSResumabilityStageSerialization) {
    auto expCtx = getExpCtx();

    DocumentSourceChangeStreamCheckResumabilitySpec spec;
    spec.setResumeToken(ResumeToken::parse(
        makeResumeToken(kDefaultTs, testUuid(), Value(), DSChangeStream::kDropCollectionOpType)));
    auto stageSpecAsBSON = BSON("" << spec.toBSON());

    validateDocumentSourceStageSerialization<DocumentSourceChangeStreamCheckResumability>(
        std::move(spec), stageSpecAsBSON, expCtx);
}

TEST_F(ChangeStreamStageTest, DSCSLookupChangePreImageStageSerialization) {
    auto expCtx = getExpCtx();

    DocumentSourceChangeStreamAddPreImageSpec spec(FullDocumentBeforeChangeModeEnum::kRequired);
    auto stageSpecAsBSON = BSON("" << spec.toBSON());

    validateDocumentSourceStageSerialization<DocumentSourceChangeStreamAddPreImage>(
        std::move(spec), stageSpecAsBSON, expCtx);
}

TEST_F(ChangeStreamStageTest, DSCSLookupChangePostImageStageSerialization) {
    auto expCtx = getExpCtx();

    DocumentSourceChangeStreamAddPostImageSpec spec(FullDocumentModeEnum::kUpdateLookup);
    auto stageSpecAsBSON = BSON("" << spec.toBSON());

    validateDocumentSourceStageSerialization<DocumentSourceChangeStreamAddPostImage>(
        std::move(spec), stageSpecAsBSON, expCtx);
}

TEST_F(ChangeStreamStageTest, CloseCursorOnInvalidateEntries) {
    OplogEntry dropColl = createCommand(BSON("drop" << nss.coll()), testUuid());
    auto execPipeline = makeExecPipeline(dropColl);
    auto lastStage = execPipeline->getStages().back();

    Document expectedDrop{
        {DSChangeStream::kIdField,
         makeResumeToken(kDefaultTs, testUuid(), Value(), DSChangeStream::kDropCollectionOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kDropCollectionOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
    };
    Document expectedInvalidate{
        {DSChangeStream::kIdField,
         makeResumeToken(kDefaultTs,
                         testUuid(),
                         Value(),
                         DSChangeStream::kDropCollectionOpType,
                         ResumeTokenData::FromInvalidate::kFromInvalidate)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kInvalidateOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kWallTimeField, Date_t()},
    };

    auto next = lastStage->getNext();
    // Transform into drop entry.
    ASSERT_DOCUMENT_EQ(next.releaseDocument(), expectedDrop);
    next = lastStage->getNext();
    // Transform into invalidate entry.
    ASSERT_DOCUMENT_EQ(next.releaseDocument(), expectedInvalidate);

    // Then throw an exception on the next call of getNext().
    ASSERT_THROWS(lastStage->getNext(), ExceptionFor<ErrorCodes::ChangeStreamInvalidated>);
}

TEST_F(ChangeStreamStageTest, CloseCursorEvenIfInvalidateEntriesGetFilteredOut) {
    OplogEntry dropColl = createCommand(BSON("drop" << nss.coll()), testUuid());
    auto execPipeline = makeExecPipeline(dropColl);
    auto lastStage = execPipeline->getStages().back();
    // Add a match stage after change stream to filter out the invalidate entries.
    auto match = DocumentSourceMatch::create(fromjson("{operationType: 'insert'}"), getExpCtx());

    auto matchStage = exec::agg::buildStageAndStitch(match, lastStage);

    // Throw an exception on the call of getNext().
    ASSERT_THROWS(matchStage->getNext(), ExceptionFor<ErrorCodes::ChangeStreamInvalidated>);
}

TEST_F(ChangeStreamStageTest, DocumentKeyShouldNotIncludeShardKeyWhenNoO2FieldInOplog) {
    const Timestamp ts(3, 45);
    const long long term = 4;
    const auto opTime = repl::OpTime(ts, term);
    const auto uuid = testUuid();

    {
        Lock::GlobalWrite lk(getExpCtx()->getOperationContext());
        std::shared_ptr<Collection> collection = std::make_shared<CollectionMock>(uuid, nss);
        CollectionCatalog::write(getExpCtx()->getOperationContext(),
                                 [&](CollectionCatalog& catalog) {
                                     catalog.registerCollection(getExpCtx()->getOperationContext(),
                                                                std::move(collection),
                                                                /*commitTime=*/boost::none);
                                 });
    }


    BSONObj docKey = BSON("_id" << 1 << "shardKey" << 2);
    auto resumeToken = makeResumeToken(ts, uuid, docKey, DSChangeStream::kInsertOpType);

    BSONObj insertDoc = BSON("_id" << 2 << "shardKey" << 3);
    auto insertEntry = makeOplogEntry(OpTypeEnum::kInsert,  // op type
                                      nss,                  // namespace
                                      insertDoc,            // o
                                      uuid,                 // uuid
                                      boost::none,          // fromMigrate
                                      boost::none,          // o2
                                      opTime);              // opTime

    // The documentKey should have just an _id in this case.
    Document expectedInsert{
        {DSChangeStream::kIdField,
         makeResumeToken(ts, uuid, D{{"_id", 2}}, DSChangeStream::kInsertOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kInsertOpType},
        {DSChangeStream::kClusterTimeField, ts},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kFullDocumentField, D{{"_id", 2}, {"shardKey", 3}}},
        {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
        {DSChangeStream::kDocumentKeyField, D{{"_id", 2}}},
    };
    checkTransformation(
        insertEntry, expectedInsert, BSON("$changeStream" << BSON("resumeAfter" << resumeToken)));

    // Verify the same behavior with resuming using 'startAfter'.
    checkTransformation(
        insertEntry, expectedInsert, BSON("$changeStream" << BSON("startAfter" << resumeToken)));
}

TEST_F(ChangeStreamStageTest, DocumentKeyShouldUseO2FieldInOplog) {
    const Timestamp ts(3, 45);
    const long long term = 4;
    const auto opTime = repl::OpTime(ts, term);
    const auto uuid = testUuid();

    {
        Lock::GlobalWrite lk(getExpCtx()->getOperationContext());
        std::shared_ptr<Collection> collection = std::make_shared<CollectionMock>(uuid, nss);
        CollectionCatalog::write(getExpCtx()->getOperationContext(),
                                 [&](CollectionCatalog& catalog) {
                                     catalog.registerCollection(getExpCtx()->getOperationContext(),
                                                                std::move(collection),
                                                                /*commitTime=*/boost::none);
                                 });
    }


    BSONObj docKey = BSON("_id" << 1);
    auto resumeToken = makeResumeToken(ts, uuid, docKey, DSChangeStream::kInsertOpType);

    BSONObj insertDoc = BSON("_id" << 2 << "shardKey" << 3);
    BSONObj o2 = BSON("_id" << 2 << "shardKey" << 3);
    auto insertEntry = makeOplogEntry(OpTypeEnum::kInsert,  // op type
                                      nss,                  // namespace
                                      insertDoc,            // o
                                      uuid,                 // uuid
                                      boost::none,          // fromMigrate
                                      o2,                   // o2
                                      opTime);              // opTime

    Document expectedInsert{
        {DSChangeStream::kIdField,
         makeResumeToken(ts, uuid, insertDoc, DSChangeStream::kInsertOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kInsertOpType},
        {DSChangeStream::kClusterTimeField, ts},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kFullDocumentField, D{{"_id", 2}, {"shardKey", 3}}},
        {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
        {DSChangeStream::kDocumentKeyField, D{{"_id", 2}, {"shardKey", 3}}},
    };
    // When o2 is present in the oplog entry, we should use its value for the document key, even if
    // the resume token doesn't contain shard key.
    checkTransformation(
        insertEntry, expectedInsert, BSON("$changeStream" << BSON("resumeAfter" << resumeToken)));

    // Verify the same behavior with resuming using 'startAfter'.
    checkTransformation(
        insertEntry, expectedInsert, BSON("$changeStream" << BSON("startAfter" << resumeToken)));
}

TEST_F(ChangeStreamStageTest, ResumeAfterFailsIfResumeTokenDoesNotContainUUID) {
    const Timestamp ts(3, 45);

    {
        Lock::GlobalWrite lk(getExpCtx()->getOperationContext());
        std::shared_ptr<Collection> collection = std::make_shared<CollectionMock>(nss);
        CollectionCatalog::write(getExpCtx()->getOperationContext(),
                                 [&](CollectionCatalog& catalog) {
                                     catalog.registerCollection(getExpCtx()->getOperationContext(),
                                                                std::move(collection),
                                                                /*commitTime=*/boost::none);
                                 });
    }

    // Create a resume token from only the timestamp.
    auto resumeToken = makeResumeToken(ts, Value(), Value(), DSChangeStream::kDropCollectionOpType);

    ASSERT_THROWS_CODE(
        DSChangeStream::createFromBson(
            BSON(DSChangeStream::kStageName << BSON("resumeAfter" << resumeToken)).firstElement(),
            getExpCtx()),
        AssertionException,
        ErrorCodes::InvalidResumeToken);
}

TEST_F(ChangeStreamStageTest, RenameFromSystemToUserCollectionShouldIncludeNotification) {
    // Renaming to a non-system collection will include a notification in the stream.
    NamespaceString systemColl =
        NamespaceString::createNamespaceString_forTest(nss.dbName(), "system.users");
    OplogEntry rename = createCommand(
        BSON("renameCollection" << systemColl.ns_forTest() << "to" << nss.ns_forTest()),
        testUuid());

    // Note that the collection rename does *not* have the queued invalidated field.
    const auto opDesc = Value(D{{"to", D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}}});
    Document expectedRename{
        {DSChangeStream::kRenameTargetNssField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
        {DSChangeStream::kIdField,
         makeResumeToken(kDefaultTs, testUuid(), opDesc, DSChangeStream::kRenameCollectionOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kRenameCollectionOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kNamespaceField,
         D{{"db", systemColl.db_forTest()}, {"coll", systemColl.coll()}}},
    };
    checkTransformation(rename, expectedRename);
}

TEST_F(ChangeStreamStageTest, RenameFromUserToSystemCollectionShouldIncludeNotification) {
    // Renaming to a system collection will include a notification in the stream.
    NamespaceString systemColl =
        NamespaceString::createNamespaceString_forTest(nss.dbName(), "system.users");
    OplogEntry rename = createCommand(
        BSON("renameCollection" << nss.ns_forTest() << "to" << systemColl.ns_forTest()),
        testUuid());

    // Note that the collection rename does *not* have the queued invalidated field.
    const auto opDesc =
        Value(D{{"to", D{{"db", systemColl.db_forTest()}, {"coll", systemColl.coll()}}}});
    Document expectedRename{
        {DSChangeStream::kRenameTargetNssField,
         D{{"db", systemColl.db_forTest()}, {"coll", systemColl.coll()}}},
        {DSChangeStream::kIdField,
         makeResumeToken(kDefaultTs, testUuid(), opDesc, DSChangeStream::kRenameCollectionOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kRenameCollectionOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
    };
    checkTransformation(rename, expectedRename);
}

TEST_F(ChangeStreamStageTest, ResumeAfterWithTokenFromInvalidateShouldFail) {
    auto expCtx = getExpCtx();

    // Need to put the collection in the collection catalog so the resume token is valid.
    {
        Lock::GlobalWrite lk(getExpCtx()->getOperationContext());
        std::shared_ptr<Collection> collection = std::make_shared<CollectionMock>(nss);
        CollectionCatalog::write(expCtx->getOperationContext(), [&](CollectionCatalog& catalog) {
            catalog.registerCollection(getExpCtx()->getOperationContext(),
                                       std::move(collection),
                                       /*commitTime=*/boost::none);
        });
    }

    const auto resumeTokenInvalidate =
        makeResumeToken(kDefaultTs,
                        testUuid(),
                        BSON("x" << 2 << "_id" << 1),
                        DSChangeStream::kInsertOpType,
                        ResumeTokenData::FromInvalidate::kFromInvalidate);

    ASSERT_THROWS_CODE(
        DSChangeStream::createFromBson(
            BSON(DSChangeStream::kStageName << BSON("resumeAfter" << resumeTokenInvalidate))
                .firstElement(),
            expCtx),
        AssertionException,
        ErrorCodes::InvalidResumeToken);
}

TEST_F(ChangeStreamStageTest, UsesResumeTokenAsSortKeyIfNeedsMergeIsFalse) {
    auto insert = makeOplogEntry(OpTypeEnum::kInsert,            // op type
                                 nss,                            // namespace
                                 BSON("x" << 2 << "_id" << 1),   // o
                                 testUuid(),                     // uuid
                                 boost::none,                    // fromMigrate
                                 BSON("x" << 2 << "_id" << 1));  // o2

    auto execPipeline = makeExecPipeline(insert.getEntry().toBSON(), kDefaultSpec);

    getExpCtx()->setMongoProcessInterface(std::make_unique<ChangeStreamMockMongoInterface>());

    getExpCtx()->setNeedsMerge(false);

    auto next = execPipeline->getStages().back()->getNext();

    auto expectedSortKey = makeResumeToken(
        kDefaultTs, testUuid(), BSON("x" << 2 << "_id" << 1), DSChangeStream::kInsertOpType);

    ASSERT_TRUE(next.isAdvanced());
    ASSERT_VALUE_EQ(next.releaseDocument().metadata().getSortKey(), Value(expectedSortKey));
}

//
// Test class for change stream of a single database.
//
class ChangeStreamStageDBTest : public ChangeStreamStageTest {
public:
    ChangeStreamStageDBTest()
        : ChangeStreamStageTest(NamespaceString::makeCollectionlessAggregateNSS(nss.dbName())) {}
};

TEST_F(ChangeStreamStageDBTest, TransformInsert) {
    auto insert = makeOplogEntry(OpTypeEnum::kInsert,
                                 nss,
                                 BSON("_id" << 1 << "x" << 2),
                                 testUuid(),
                                 boost::none,
                                 BSON("x" << 2 << "_id" << 1));

    Document expectedInsert{
        {DSChangeStream::kIdField,
         makeResumeToken(
             kDefaultTs, testUuid(), BSON("x" << 2 << "_id" << 1), DSChangeStream::kInsertOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kInsertOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kFullDocumentField, D{{"_id", 1}, {"x", 2}}},
        {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
        {DSChangeStream::kDocumentKeyField, D{{"x", 2}, {"_id", 1}}},  // Note _id <-> x reversal.
    };
    checkTransformation(insert, expectedInsert);
}

TEST_F(ChangeStreamStageDBTest, TransformInsertShowExpandedEvents) {
    auto insert = makeOplogEntry(OpTypeEnum::kInsert,
                                 nss,
                                 BSON("_id" << 1 << "x" << 2),
                                 testUuid(),
                                 boost::none,
                                 BSON("x" << 2 << "_id" << 1));

    Document expectedInsert{
        {DSChangeStream::kIdField,
         makeResumeToken(
             kDefaultTs, testUuid(), BSON("x" << 2 << "_id" << 1), DSChangeStream::kInsertOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kInsertOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kCollectionUuidField, testUuid()},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kFullDocumentField, D{{"_id", 1}, {"x", 2}}},
        {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
        {DSChangeStream::kDocumentKeyField, D{{"x", 2}, {"_id", 1}}},  // Note _id <-> x reversal.
    };
    checkTransformation(insert, expectedInsert, kShowExpandedEventsSpec);
}

TEST_F(ChangeStreamStageDBTest, InsertOnOtherCollections) {
    NamespaceString otherNss =
        NamespaceString::createNamespaceString_forTest("unittests.other_collection.");
    auto insertOtherColl = makeOplogEntry(OpTypeEnum::kInsert,
                                          otherNss,
                                          BSON("_id" << 1 << "x" << 2),
                                          testUuid(),
                                          boost::none,
                                          BSON("x" << 2 << "_id" << 1));

    // Insert on another collection in the same database.
    Document expectedInsert{
        {DSChangeStream::kIdField,
         makeResumeToken(
             kDefaultTs, testUuid(), BSON("x" << 2 << "_id" << 1), DSChangeStream::kInsertOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kInsertOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kFullDocumentField, D{{"_id", 1}, {"x", 2}}},
        {DSChangeStream::kNamespaceField,
         D{{"db", otherNss.db_forTest()}, {"coll", otherNss.coll()}}},
        {DSChangeStream::kDocumentKeyField, D{{"x", 2}, {"_id", 1}}},  // Note _id <-> x reversal.
    };
    checkTransformation(insertOtherColl, expectedInsert);
}

TEST_F(ChangeStreamStageDBTest, MatchFiltersChangesOnOtherDatabases) {
    std::set<NamespaceString> unmatchedNamespaces = {
        // Namespace starts with the db name, but is longer.
        NamespaceString::createNamespaceString_forTest("unittests2.coll"),
        // Namespace contains the db name, but not at the front.
        NamespaceString::createNamespaceString_forTest("test.unittests"),
        // Namespace contains the db name + dot.
        NamespaceString::createNamespaceString_forTest("test.unittests.coll"),
        // Namespace contains the db name + dot but is followed by $.
        NamespaceString::createNamespaceString_forTest("unittests.$cmd"),
    };

    // Insert into another database.
    for (auto& ns : unmatchedNamespaces) {
        auto insert = makeOplogEntry(OpTypeEnum::kInsert, ns, BSON("_id" << 1));
        checkTransformation(insert, boost::none);
    }
}

TEST_F(ChangeStreamStageDBTest, MatchFiltersAllSystemDotCollections) {
    auto nss = NamespaceString::createNamespaceString_forTest("unittests.system.coll");
    auto insert = makeOplogEntry(OpTypeEnum::kInsert, nss, BSON("_id" << 1));
    checkTransformation(insert, boost::none);

    nss = NamespaceString::createNamespaceString_forTest("unittests.system.users");
    insert = makeOplogEntry(OpTypeEnum::kInsert, nss, BSON("_id" << 1));
    checkTransformation(insert, boost::none);

    nss = NamespaceString::createNamespaceString_forTest("unittests.system.roles");
    insert = makeOplogEntry(OpTypeEnum::kInsert, nss, BSON("_id" << 1));
    checkTransformation(insert, boost::none);

    nss = NamespaceString::createNamespaceString_forTest("unittests.system.keys");
    insert = makeOplogEntry(OpTypeEnum::kInsert, nss, BSON("_id" << 1));
    checkTransformation(insert, boost::none);
}

TEST_F(ChangeStreamStageDBTest, ShowSystemEventsReturnsSystemJsOnlyWithSystemJsPrivilege) {
    const auto spec = fromjson("{$changeStream: {showSystemEvents: true}}");
    const auto systemJsNss = NamespaceString::createNamespaceString_forTest(
        nss.dbName(), NamespaceString::kSystemDotJavascriptCollectionName);
    auto insert = makeOplogEntry(OpTypeEnum::kInsert,
                                 systemJsNss,
                                 BSON("_id" << 1),
                                 testUuid(),
                                 boost::none,
                                 BSON("_id" << 1));
    Document expectedInsert{
        {DSChangeStream::kIdField,
         makeResumeToken(kDefaultTs, testUuid(), BSON("_id" << 1), DSChangeStream::kInsertOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kInsertOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kFullDocumentField, D{{"_id", 1}}},
        {DSChangeStream::kNamespaceField,
         D{{"db", systemJsNss.db_forTest()}, {"coll", systemJsNss.coll()}}},
        {DSChangeStream::kDocumentKeyField, D{{"_id", 1}}},
    };

    // Without authorization enforcement the system.js event is returned.
    checkTransformation(insert, expectedInsert, spec);

    // A user who can read the database, but not its system.js collection, does not see the event.
    auto* client = getExpCtx()->getOperationContext()->getClient();
    const Privilege dbPrivilege(ResourcePattern::forDatabaseName(nss.dbName()),
                                kChangeStreamReadActions);
    setClientPrivileges(client, {dbPrivilege});
    checkTransformation(insert, boost::none, spec);

    // Granting read access to system.js makes the event visible again.
    setClientPrivileges(
        client,
        {dbPrivilege,
         Privilege(ResourcePattern::forExactNamespace(systemJsNss), kChangeStreamReadActions)});
    checkTransformation(insert, expectedInsert, spec);
}

TEST_F(ChangeStreamStageDBTest, TransformsEntriesForLegalClientCollectionsWithSystem) {
    std::set<NamespaceString> allowedNamespaces = {
        NamespaceString::createNamespaceString_forTest("unittests.coll.system"),
        NamespaceString::createNamespaceString_forTest("unittests.coll.system.views"),
        NamespaceString::createNamespaceString_forTest("unittests.systemx"),
    };

    for (auto& ns : allowedNamespaces) {
        auto insert = makeOplogEntry(
            OpTypeEnum::kInsert, ns, BSON("_id" << 1), testUuid(), boost::none, BSON("_id" << 1));
        Document expectedInsert{
            {DSChangeStream::kIdField,
             makeResumeToken(
                 kDefaultTs, testUuid(), BSON("_id" << 1), DSChangeStream::kInsertOpType)},
            {DSChangeStream::kOperationTypeField, DSChangeStream::kInsertOpType},
            {DSChangeStream::kClusterTimeField, kDefaultTs},
            {DSChangeStream::kWallTimeField, Date_t()},
            {DSChangeStream::kFullDocumentField, D{{"_id", 1}}},
            {DSChangeStream::kNamespaceField, D{{"db", ns.db_forTest()}, {"coll", ns.coll()}}},
            {DSChangeStream::kDocumentKeyField, D{{"_id", 1}}},
        };
        checkTransformation(insert, expectedInsert);
    }
}

TEST_F(ChangeStreamStageDBTest, TransformUpdateFieldsVMissingWithId) {
    // An _id field in the update oplog entry implies a replace.
    BSONObj o = BSON("_id" << 1 << "$set" << BSON("y" << 1));
    BSONObj o2 = BSON("_id" << 1 << "x" << 2);
    auto replace = makeOplogEntry(OpTypeEnum::kUpdate, nss, o, testUuid(), boost::none, o2);

    Document expectedReplace{
        {DSChangeStream::kIdField,
         makeResumeToken(kDefaultTs, testUuid(), o2, DSChangeStream::kReplaceOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kReplaceOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kFullDocumentField, D{{"_id", 1}, {"$set", D{{"y", 1}}}}},
        {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
        {DSChangeStream::kDocumentKeyField, D{{"_id", 1}, {"x", 2}}},
    };

    checkTransformation(replace, expectedReplace);
}

TEST_F(ChangeStreamStageDBTest, TransformUpdateFieldsVMissingWithoutId) {
    // A missing _id field and a missing $v field in the update oplog entry implies a $v:1 update
    // oplog entry, which is no longer supported.
    BSONObj o = BSON("$set" << BSON("y" << 1));
    BSONObj o2 = BSON("_id" << 1 << "x" << 2);
    auto updateField = makeOplogEntry(OpTypeEnum::kUpdate, nss, o, testUuid(), boost::none, o2);
    checkTransformation(updateField, boost::none, kDefaultSpec, {}, {}, {}, 6741200);
}

TEST_F(ChangeStreamStageDBTest, TransformUpdateFieldsInvalidV) {
    // A $v field in the update oplog entry without an _id field requires '$v:2'.
    BSONObj o = BSON("$v" << "ABC" << "diff" << BSON("i" << BSON("v" << 5)));
    BSONObj o2 = BSON("_id" << 1 << "x" << 2);
    auto updateField = makeOplogEntry(OpTypeEnum::kUpdate, nss, o, testUuid(), boost::none, o2);
    checkTransformation(updateField, boost::none, kDefaultSpec, {}, {}, {}, 6741200);
}

TEST_F(ChangeStreamStageDBTest, TransformUpdateFieldsDeltaUpdateNonV2NotSupported) {
    BSONObj diff = BSON("u" << BSON("y" << 1));
    BSONObj o = BSON("diff" << diff << "$v" << 3);
    BSONObj o2 = BSON("_id" << 1 << "x" << 2);
    auto updateField = makeOplogEntry(OpTypeEnum::kUpdate, nss, o, testUuid(), boost::none, o2);
    checkTransformation(updateField, boost::none, kDefaultSpec, {}, {}, {}, 6741200);
}

TEST_F(ChangeStreamStageDBTest, TransformUpdateFieldsDeltaUpdate) {
    BSONObj diff = BSON("u" << BSON("y" << 1));
    BSONObj o = BSON("diff" << diff << "$v" << 2);
    BSONObj o2 = BSON("_id" << 1 << "x" << 2);
    auto updateField = makeOplogEntry(OpTypeEnum::kUpdate, nss, o, testUuid(), boost::none, o2);

    const auto expectedUpdateField =
        makeExpectedUpdateEvent(kDefaultTs,
                                nss,
                                o2,
                                D{{"updatedFields", D{{"y", 1}}},
                                  {"removedFields", std::vector<V>()},
                                  {"truncatedArrays", std::vector<V>()}});
    checkTransformation(updateField, expectedUpdateField);
}

TEST_F(ChangeStreamStageDBTest, TransformUpdateFieldsModifierUpdate) {
    BSONObj o = BSON("x" << 2 << "y" << 1);
    BSONObj o2 = BSON("_id" << 1);
    auto updateField = makeOplogEntry(OpTypeEnum::kUpdate, nss, o, testUuid(), boost::none, o2);
    checkTransformation(updateField, boost::none, kDefaultSpec, {}, {}, {}, 6741200);
}

TEST_F(ChangeStreamStageDBTest, TransformRemoveFields) {
    BSONObj diff = BSON("d" << BSON("y" << false));
    BSONObj o = BSON("diff" << diff << "$v" << 2);
    BSONObj o2 = BSON("_id" << 1 << "x" << 2);
    auto removeField = makeOplogEntry(OpTypeEnum::kUpdate,  // op type
                                      nss,                  // namespace
                                      o,                    // o
                                      testUuid(),           // uuid
                                      boost::none,          // fromMigrate
                                      o2);                  // o2

    const auto expectedRemoveField =
        makeExpectedUpdateEvent(kDefaultTs,
                                nss,
                                o2,
                                D{{"updatedFields", D{}},
                                  {"removedFields", {"y"sv}},
                                  {"truncatedArrays", std::vector<V>()}});
    checkTransformation(removeField, expectedRemoveField);
}

TEST_F(ChangeStreamStageDBTest, TransformReplace) {
    BSONObj o = BSON("_id" << 1 << "x" << 2 << "y" << 1);
    BSONObj o2 = BSON("_id" << 1 << "x" << 2);
    auto replace = makeOplogEntry(OpTypeEnum::kUpdate,  // op type
                                  nss,                  // namespace
                                  o,                    // o
                                  testUuid(),           // uuid
                                  boost::none,          // fromMigrate
                                  o2);                  // o2

    // Replace
    Document expectedReplace{
        {DSChangeStream::kIdField,
         makeResumeToken(kDefaultTs, testUuid(), o2, DSChangeStream::kReplaceOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kReplaceOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kFullDocumentField, D{{"_id", 1}, {"x", 2}, {"y", 1}}},
        {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
        {DSChangeStream::kDocumentKeyField, D{{"_id", 1}, {"x", 2}}},
    };
    checkTransformation(replace, expectedReplace);
}

TEST_F(ChangeStreamStageDBTest, TransformReplaceWithVField) {
    BSONObj o = BSON("_id" << 1 << "x" << 2 << "y" << 1 << "$v" << 2);
    BSONObj o2 = BSON("_id" << 1);
    auto replace = makeOplogEntry(OpTypeEnum::kUpdate,  // op type
                                  nss,                  // namespace
                                  o,                    // o
                                  testUuid(),           // uuid
                                  boost::none,          // fromMigrate
                                  o2);                  // o2

    // Replace
    Document expectedReplace{
        {DSChangeStream::kIdField,
         makeResumeToken(kDefaultTs, testUuid(), o2, DSChangeStream::kReplaceOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kReplaceOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kFullDocumentField, D{{"_id", 1}, {"x", 2}, {"y", 1}, {"$v", 2}}},
        {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
        {DSChangeStream::kDocumentKeyField, D{{"_id", 1}}},
    };
    checkTransformation(replace, expectedReplace);
}

TEST_F(ChangeStreamStageDBTest, TransformDelete) {
    BSONObj o = BSON("_id" << 1 << "x" << 2);
    auto deleteEntry = makeOplogEntry(OpTypeEnum::kDelete,  // op type
                                      nss,                  // namespace
                                      o,                    // o
                                      testUuid(),           // uuid
                                      boost::none,          // fromMigrate
                                      boost::none);         // o2

    // Delete
    Document expectedDelete{
        {DSChangeStream::kIdField,
         makeResumeToken(kDefaultTs, testUuid(), o, DSChangeStream::kDeleteOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kDeleteOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
        {DSChangeStream::kDocumentKeyField, D{{"_id", 1}, {"x", 2}}},
    };
    checkTransformation(deleteEntry, expectedDelete);

    bool fromMigrate = false;  // also check actual "fromMigrate: false" not filtered
    auto deleteEntry2 = makeOplogEntry(deleteEntry.getOpType(),    // op type
                                       deleteEntry.getNss(),       // namespace
                                       deleteEntry.getObject(),    // o
                                       deleteEntry.getUuid(),      // uuid
                                       fromMigrate,                // fromMigrate
                                       deleteEntry.getObject2());  // o2

    checkTransformation(deleteEntry2, expectedDelete);
}

TEST_F(ChangeStreamStageDBTest, TransformDeleteFromMigrate) {
    bool fromMigrate = true;
    auto deleteEntry = makeOplogEntry(OpTypeEnum::kDelete,  // op type
                                      nss,                  // namespace
                                      BSON("_id" << 1),     // o
                                      boost::none,          // uuid
                                      fromMigrate,          // fromMigrate
                                      boost::none);         // o2

    checkTransformation(deleteEntry, boost::none);
}

TEST_F(ChangeStreamStageDBTest, TransformDeleteFromMigrateShowMigrations) {
    unittest::ServerParameterGuard emitFromMigrate("changeStreamsEmitFromMigrate", true);

    bool fromMigrate = true;
    BSONObj o = BSON("_id" << 1 << "x" << 2);
    auto deleteEntry = makeOplogEntry(OpTypeEnum::kDelete,  // op type
                                      nss,                  // namespace
                                      o,                    // o
                                      testUuid(),           // uuid
                                      fromMigrate,          // fromMigrate
                                      boost::none);         // o2

    // Delete
    auto spec = fromjson("{$changeStream: {showMigrationEvents: true}}");
    Document expectedDelete{
        {DSChangeStream::kIdField,
         makeResumeToken(kDefaultTs, testUuid(), o, DSChangeStream::kDeleteOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kDeleteOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
        {DSChangeStream::kDocumentKeyField, D{{"_id", 1}, {"x", 2}}},
        {DSChangeStream::kFromMigrateField, true},
    };

    checkTransformation(deleteEntry, expectedDelete, spec);
}

TEST_F(ChangeStreamStageDBTest, TransformDeleteFromMigrateShowMigrationsDontEmitFromMigrate) {
    unittest::ServerParameterGuard emitFromMigrate("changeStreamsEmitFromMigrate", false);

    bool fromMigrate = true;
    BSONObj o = BSON("_id" << 1 << "x" << 2);
    auto deleteEntry = makeOplogEntry(OpTypeEnum::kDelete,  // op type
                                      nss,                  // namespace
                                      o,                    // o
                                      testUuid(),           // uuid
                                      fromMigrate,          // fromMigrate
                                      boost::none);         // o2

    // Delete
    auto spec = fromjson("{$changeStream: {showMigrationEvents: true}}");
    Document expectedDelete{
        {DSChangeStream::kIdField,
         makeResumeToken(kDefaultTs, testUuid(), o, DSChangeStream::kDeleteOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kDeleteOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
        {DSChangeStream::kDocumentKeyField, D{{"_id", 1}, {"x", 2}}},
    };

    checkTransformation(deleteEntry, expectedDelete, spec);
}


TEST_F(ChangeStreamStageDBTest, TransformEventWithFromMigrateSetToFalseInOplog) {
    unittest::ServerParameterGuard emitFromMigrate("changeStreamsEmitFromMigrate", true);

    bool fromMigrate = false;
    BSONObj o = BSON("_id" << 1 << "x" << 2);
    auto deleteEntry = makeOplogEntry(OpTypeEnum::kDelete,  // op type
                                      nss,                  // namespace
                                      o,                    // o
                                      testUuid(),           // uuid
                                      fromMigrate,          // fromMigrate
                                      boost::none);         // o2

    auto spec = fromjson("{$changeStream: {showMigrationEvents: true}}");

    // The transformed change event should not have a 'fromMigrate' field set in it.
    Document expectedDelete{
        {DSChangeStream::kIdField,
         makeResumeToken(kDefaultTs, testUuid(), o, DSChangeStream::kDeleteOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kDeleteOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
        {DSChangeStream::kDocumentKeyField, D{{"_id", 1}, {"x", 2}}},
    };

    checkTransformation(deleteEntry, expectedDelete, spec);
}

TEST_F(ChangeStreamStageDBTest, TransformDrop) {
    OplogEntry dropColl = createCommand(BSON("drop" << nss.coll()), testUuid());
    Document expectedDrop{
        {DSChangeStream::kIdField,
         makeResumeToken(kDefaultTs, testUuid(), Value(), DSChangeStream::kDropCollectionOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kDropCollectionOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
    };
    checkTransformation(dropColl, expectedDrop);
}

TEST_F(ChangeStreamStageDBTest, TransformRename) {
    NamespaceString otherColl = NamespaceString::createNamespaceString_forTest("test.bar");
    OplogEntry rename = createCommand(
        BSON("renameCollection" << nss.ns_forTest() << "to" << otherColl.ns_forTest()), testUuid());

    const auto opDesc =
        Value(D{{"to", D{{"db", otherColl.db_forTest()}, {"coll", otherColl.coll()}}}});
    Document expectedRename{
        {DSChangeStream::kRenameTargetNssField,
         D{{"db", otherColl.db_forTest()}, {"coll", otherColl.coll()}}},
        {DSChangeStream::kIdField,
         makeResumeToken(kDefaultTs, testUuid(), opDesc, DSChangeStream::kRenameCollectionOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kRenameCollectionOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
    };
    checkTransformation(rename, expectedRename);
}

TEST_F(ChangeStreamStageDBTest, TransformDropDatabase) {
    OplogEntry dropDB = createCommand(BSON("dropDatabase" << 1), boost::none, false);

    // Drop database entry doesn't have a UUID.
    Document expectedDropDatabase{
        {DSChangeStream::kIdField,
         makeResumeToken(kDefaultTs, Value(), Value(), DSChangeStream::kDropDatabaseOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kDropDatabaseOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}}},
    };
    Document expectedInvalidate{
        {DSChangeStream::kIdField,
         makeResumeToken(kDefaultTs,
                         Value(),
                         Value(),
                         DSChangeStream::kDropDatabaseOpType,
                         ResumeTokenData::FromInvalidate::kFromInvalidate)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kInvalidateOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kWallTimeField, Date_t()},
    };

    checkTransformation(dropDB, expectedDropDatabase, kDefaultSpec, expectedInvalidate);
}

TEST_F(ChangeStreamStageDBTest, TransformDropDatabaseShowExpandedEvents) {
    OplogEntry dropDB = createCommand(BSON("dropDatabase" << 1), boost::none, false);

    // Drop database entry doesn't have a UUID.
    Document expectedDropDatabase{
        {DSChangeStream::kIdField,
         makeResumeToken(kDefaultTs, Value(), Value(), DSChangeStream::kDropDatabaseOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kDropDatabaseOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}}},
    };
    Document expectedInvalidate{
        {DSChangeStream::kIdField,
         makeResumeToken(kDefaultTs,
                         Value(),
                         Value(),
                         DSChangeStream::kDropDatabaseOpType,
                         ResumeTokenData::FromInvalidate::kFromInvalidate)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kInvalidateOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kWallTimeField, Date_t()},
    };

    checkTransformation(dropDB, expectedDropDatabase, kShowExpandedEventsSpec, expectedInvalidate);
}

TEST_F(ChangeStreamStageDBTest, MatchFiltersOperationsOnSystemCollections) {
    NamespaceString systemColl =
        NamespaceString::createNamespaceString_forTest(nss.dbName(), "system.users");
    OplogEntry insert = makeOplogEntry(OpTypeEnum::kInsert, systemColl, BSON("_id" << 1));
    checkTransformation(insert, boost::none);

    OplogEntry dropColl = createCommand(BSON("drop" << systemColl.coll()), testUuid());
    checkTransformation(dropColl, boost::none);

    // Rename from a 'system' collection to another 'system' collection should not include a
    // notification.
    NamespaceString renamedSystemColl(NamespaceString::makeSystemDotViewsNamespace(nss.dbName()));
    OplogEntry rename = createCommand(BSON("renameCollection" << systemColl.ns_forTest() << "to"
                                                              << renamedSystemColl.ns_forTest()),
                                      testUuid());
    checkTransformation(rename, boost::none);
}

TEST_F(ChangeStreamStageDBTest, RenameFromSystemToUserCollectionShouldIncludeNotification) {
    // Renaming to a non-system collection will include a notification in the stream.
    NamespaceString systemColl =
        NamespaceString::createNamespaceString_forTest(nss.dbName(), "system.users");
    NamespaceString renamedColl =
        NamespaceString::createNamespaceString_forTest(nss.dbName(), "non_system_coll");
    OplogEntry rename = createCommand(
        BSON("renameCollection" << systemColl.ns_forTest() << "to" << renamedColl.ns_forTest()),
        testUuid());

    // Note that the collection rename does *not* have the queued invalidated field.
    const auto opDesc =
        Value(D{{"to", D{{"db", renamedColl.db_forTest()}, {"coll", renamedColl.coll()}}}});
    Document expectedRename{
        {DSChangeStream::kRenameTargetNssField,
         D{{"db", renamedColl.db_forTest()}, {"coll", renamedColl.coll()}}},
        {DSChangeStream::kIdField,
         makeResumeToken(kDefaultTs, testUuid(), opDesc, DSChangeStream::kRenameCollectionOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kRenameCollectionOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kNamespaceField,
         D{{"db", systemColl.db_forTest()}, {"coll", systemColl.coll()}}},
    };
    checkTransformation(rename, expectedRename);
}

TEST_F(ChangeStreamStageDBTest, RenameFromUserToSystemCollectionShouldIncludeNotification) {
    // Renaming to a system collection will include a notification in the stream.
    NamespaceString systemColl =
        NamespaceString::createNamespaceString_forTest(nss.dbName(), "system.users");
    OplogEntry rename = createCommand(
        BSON("renameCollection" << nss.ns_forTest() << "to" << systemColl.ns_forTest()),
        testUuid());

    // Note that the collection rename does *not* have the queued invalidated field.
    const auto opDesc =
        Value(D{{"to", D{{"db", systemColl.db_forTest()}, {"coll", systemColl.coll()}}}});
    Document expectedRename{
        {DSChangeStream::kRenameTargetNssField,
         D{{"db", systemColl.db_forTest()}, {"coll", systemColl.coll()}}},
        {DSChangeStream::kIdField,
         makeResumeToken(kDefaultTs, testUuid(), opDesc, DSChangeStream::kRenameCollectionOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kRenameCollectionOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
    };
    checkTransformation(rename, expectedRename);
}

TEST_F(ChangeStreamStageDBTest, MatchFiltersNoOp) {
    OplogEntry noOp = makeOplogEntry(OpTypeEnum::kNoop,
                                     NamespaceString::kEmpty,
                                     BSON(repl::kNewPrimaryMsgField << repl::kNewPrimaryMsg));
    checkTransformation(noOp, boost::none);
}

TEST_F(ChangeStreamStageDBTest, DocumentKeyShouldNotIncludeShardKeyWhenNoO2FieldInOplog) {
    const Timestamp ts(3, 45);
    const long long term = 4;
    const auto opTime = repl::OpTime(ts, term);
    const auto uuid = testUuid();

    {
        Lock::GlobalWrite lk(getExpCtx()->getOperationContext());
        std::shared_ptr<Collection> collection = std::make_shared<CollectionMock>(uuid, nss);
        CollectionCatalog::write(getExpCtx()->getOperationContext(),
                                 [&](CollectionCatalog& catalog) {
                                     catalog.registerCollection(getExpCtx()->getOperationContext(),
                                                                std::move(collection),
                                                                /*commitTime=*/boost::none);
                                 });
    }

    BSONObj docKey = BSON("_id" << 1 << "shardKey" << 2);
    auto resumeToken = makeResumeToken(ts, uuid, docKey, DSChangeStream::kInsertOpType);

    BSONObj insertDoc = BSON("_id" << 2 << "shardKey" << 3);
    auto insertEntry = makeOplogEntry(OpTypeEnum::kInsert,  // op type
                                      nss,                  // namespace
                                      insertDoc,            // o
                                      uuid,                 // uuid
                                      boost::none,          // fromMigrate
                                      boost::none,          // o2
                                      opTime);              // opTime

    // The documentKey should just have an _id in this case.
    Document expectedInsert{
        {DSChangeStream::kIdField,
         makeResumeToken(ts, uuid, D{{"_id", 2}}, DSChangeStream::kInsertOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kInsertOpType},
        {DSChangeStream::kClusterTimeField, ts},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kFullDocumentField, D{{"_id", 2}, {"shardKey", 3}}},
        {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
        {DSChangeStream::kDocumentKeyField, D{{"_id", 2}}},
    };
    checkTransformation(
        insertEntry, expectedInsert, BSON("$changeStream" << BSON("resumeAfter" << resumeToken)));
}

TEST_F(ChangeStreamStageDBTest, DocumentKeyShouldUseO2FieldInOplog) {
    const Timestamp ts(3, 45);
    const long long term = 4;
    const auto opTime = repl::OpTime(ts, term);
    const auto uuid = testUuid();

    {
        Lock::GlobalWrite lk(getExpCtx()->getOperationContext());
        std::shared_ptr<Collection> collection = std::make_shared<CollectionMock>(uuid, nss);
        CollectionCatalog::write(getExpCtx()->getOperationContext(),
                                 [&](CollectionCatalog& catalog) {
                                     catalog.registerCollection(getExpCtx()->getOperationContext(),
                                                                std::move(collection),
                                                                /*commitTime=*/boost::none);
                                 });
    }

    BSONObj docKey = BSON("_id" << 1);
    auto resumeToken = makeResumeToken(ts, uuid, docKey, DSChangeStream::kInsertOpType);

    BSONObj insertDoc = BSON("_id" << 2 << "shardKey" << 3);
    BSONObj o2 = BSON("_id" << 2 << "shardKey" << 3);
    auto insertEntry = makeOplogEntry(OpTypeEnum::kInsert,  // op type
                                      nss,                  // namespace
                                      insertDoc,            // o
                                      uuid,                 // uuid
                                      boost::none,          // fromMigrate
                                      o2,                   // o2
                                      opTime);              // opTime

    Document expectedInsert{
        {DSChangeStream::kIdField,
         makeResumeToken(ts, uuid, insertDoc, DSChangeStream::kInsertOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kInsertOpType},
        {DSChangeStream::kClusterTimeField, ts},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kFullDocumentField, D{{"_id", 2}, {"shardKey", 3}}},
        {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
        {DSChangeStream::kDocumentKeyField, D{{"_id", 2}, {"shardKey", 3}}},
    };
    // When o2 is present in the oplog entry, we should use its value for the document key, even if
    // the resume token doesn't contain shard key.
    checkTransformation(
        insertEntry, expectedInsert, BSON("$changeStream" << BSON("resumeAfter" << resumeToken)));
}

TEST_F(ChangeStreamStageDBTest, ResumeAfterWithTokenFromInvalidateShouldFail) {
    auto expCtx = getExpCtx();

    // Need to put the collection in the collection catalog so the resume token is valid.
    {
        Lock::GlobalWrite lk(getExpCtx()->getOperationContext());
        std::shared_ptr<Collection> collection = std::make_shared<CollectionMock>(nss);
        CollectionCatalog::write(expCtx->getOperationContext(), [&](CollectionCatalog& catalog) {
            catalog.registerCollection(getExpCtx()->getOperationContext(),
                                       std::move(collection),
                                       /*commitTime=*/boost::none);
        });
    }

    const auto resumeTokenInvalidate =
        makeResumeToken(kDefaultTs,
                        testUuid(),
                        BSON("x" << 2 << "_id" << 1),
                        DSChangeStream::kInsertOpType,
                        ResumeTokenData::FromInvalidate::kFromInvalidate);

    ASSERT_THROWS_CODE(
        DSChangeStream::createFromBson(
            BSON(DSChangeStream::kStageName << BSON("resumeAfter" << resumeTokenInvalidate))
                .firstElement(),
            expCtx),
        AssertionException,
        ErrorCodes::InvalidResumeToken);
}

TEST_F(ChangeStreamStageDBTest, ResumeAfterWithTokenFromDropDatabase) {
    const auto uuid = testUuid();

    {
        Lock::GlobalWrite lk(getExpCtx()->getOperationContext());
        std::shared_ptr<Collection> collection = std::make_shared<CollectionMock>(uuid, nss);
        CollectionCatalog::write(getExpCtx()->getOperationContext(),
                                 [&](CollectionCatalog& catalog) {
                                     catalog.registerCollection(getExpCtx()->getOperationContext(),
                                                                std::move(collection),
                                                                /*commitTime=*/boost::none);
                                 });
    }

    // Create a resume token from only the timestamp, similar to a 'dropDatabase' entry.
    auto resumeToken = makeResumeToken(kDefaultTs,
                                       Value(),
                                       Value(),
                                       DSChangeStream::kInsertOpType,
                                       ResumeTokenData::FromInvalidate::kNotFromInvalidate);

    BSONObj insertDoc = BSON("_id" << 2);
    auto insertEntry =
        makeOplogEntry(OpTypeEnum::kInsert, nss, insertDoc, testUuid(), boost::none, insertDoc);

    Document expectedInsert{
        {DSChangeStream::kIdField,
         makeResumeToken(kDefaultTs, testUuid(), insertDoc, DSChangeStream::kInsertOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kInsertOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kFullDocumentField, D{{"_id", 2}}},
        {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
        {DSChangeStream::kDocumentKeyField, D{{"_id", 2}}},
    };
    checkTransformation(
        insertEntry, expectedInsert, BSON("$changeStream" << BSON("resumeAfter" << resumeToken)));
}


TEST_F(ChangeStreamStageDBTest, StartAfterSucceedsEvenIfResumeTokenDoesNotContainUUID) {
    const auto uuid = testUuid();

    {
        Lock::GlobalWrite lk(getExpCtx()->getOperationContext());
        std::shared_ptr<Collection> collection = std::make_shared<CollectionMock>(uuid, nss);
        CollectionCatalog::write(getExpCtx()->getOperationContext(),
                                 [&](CollectionCatalog& catalog) {
                                     catalog.registerCollection(getExpCtx()->getOperationContext(),
                                                                std::move(collection),
                                                                /*commitTime=*/boost::none);
                                 });
    }

    // Create a resume token from only the timestamp, similar to a 'dropDatabase' entry.
    auto resumeToken =
        makeResumeToken(kDefaultTs, Value(), Value(), DSChangeStream::kDropDatabaseOpType);

    BSONObj insertDoc = BSON("_id" << 2);
    auto insertEntry =
        makeOplogEntry(OpTypeEnum::kInsert, nss, insertDoc, uuid, boost::none, insertDoc);

    Document expectedInsert{
        {DSChangeStream::kIdField,
         makeResumeToken(kDefaultTs, uuid, insertDoc, DSChangeStream::kInsertOpType)},
        {DSChangeStream::kOperationTypeField, DSChangeStream::kInsertOpType},
        {DSChangeStream::kClusterTimeField, kDefaultTs},
        {DSChangeStream::kWallTimeField, Date_t()},
        {DSChangeStream::kFullDocumentField, D{{"_id", 2}}},
        {DSChangeStream::kNamespaceField, D{{"db", nss.db_forTest()}, {"coll", nss.coll()}}},
        {DSChangeStream::kDocumentKeyField, D{{"_id", 2}}},
    };
    checkTransformation(
        insertEntry, expectedInsert, BSON("$changeStream" << BSON("startAfter" << resumeToken)));
}

//
// Tests the stages in a basic collection-level change stream without any additional pipeline steps.
//
TEST_F(ChangeStreamStageTest, BasicCollectionChangeStreamStagesOrder) {
    // We enable the 'showExpandedEvents' flag to avoid injecting an additional $match stage which
    // filters out newly added events.
    const std::vector<BSONObj> rawPipeline = {
        change_stream_test_helper::kShowExpandedEventsSpec,
    };

    auto pipeline = buildTestPipelineForCollection(rawPipeline);
    ASSERT_TRUE(getExpCtx()->isSingleNamespaceAggregation());
    ASSERT_FALSE(getExpCtx()->isClusterAggregation());

    assertStagesNameOrder(std::move(pipeline),
                          {"$_internalChangeStreamOplogMatch",
                           "$_internalChangeStreamUnwindTransaction",
                           "$_internalChangeStreamTransform",
                           "$_internalChangeStreamCheckInvalidate",
                           "$_internalChangeStreamCheckResumability",
                           "$_internalChangeStreamHandleTopologyChange"});
}

//
// Tests the stages in a basic database-level change stream without any additional pipeline steps.
//
TEST_F(ChangeStreamStageTest, BasicDatabaseChangeStreamStagesOrder) {
    // We enable the 'showExpandedEvents' flag to avoid injecting an additional $match stage which
    // filters out newly added events.
    const std::vector<BSONObj> rawPipeline = {
        change_stream_test_helper::kShowExpandedEventsSpec,
    };

    auto pipeline = buildTestPipelineForDatabase(rawPipeline);
    ASSERT_FALSE(getExpCtx()->isSingleNamespaceAggregation());
    ASSERT_FALSE(getExpCtx()->isClusterAggregation());

    assertStagesNameOrder(std::move(pipeline),
                          {"$_internalChangeStreamOplogMatch",
                           "$_internalChangeStreamUnwindTransaction",
                           "$_internalChangeStreamTransform",
                           "$_internalChangeStreamCheckInvalidate",
                           "$_internalChangeStreamCheckResumability",
                           "$_internalChangeStreamHandleTopologyChange"});
}

//
// Tests the stages in a basic all-cluster change stream without any additional pipeline steps.
// Notably in this case the pipeline will not contain the 'checkInvalidate' stage.
//
TEST_F(ChangeStreamStageTest, BasicAllClusterChangeStreamStagesOrder) {
    // We enable the 'showExpandedEvents' flag to avoid injecting an additional $match stage which
    // filters out newly added events.
    const std::vector<BSONObj> rawPipeline = {
        BSON("$changeStream" << BSON("showExpandedEvents" << true << "allChangesForCluster"
                                                          << true)),
    };

    auto pipeline = buildTestPipelineForCluster(rawPipeline);
    ASSERT_FALSE(getExpCtx()->isSingleNamespaceAggregation());
    ASSERT_TRUE(getExpCtx()->isClusterAggregation());

    assertStagesNameOrder(std::move(pipeline),
                          {"$_internalChangeStreamOplogMatch",
                           "$_internalChangeStreamUnwindTransaction",
                           "$_internalChangeStreamTransform",
                           "$_internalChangeStreamCheckResumability",
                           "$_internalChangeStreamHandleTopologyChange"});
}

//
// Tests the stages in a basic collection-level v2 change stream without any additional pipeline
// steps.
//
TEST_F(ChangeStreamStageTest, BasicCollectionChangeStreamV2StagesOrder) {
    unittest::ServerParameterGuard preciseShardTargetingEnabler(
        "featureFlagChangeStreamPreciseShardTargeting", true);
    unittest::ServerParameterGuard changeStreamReaderV2Enabler("featureFlagChangeStreamReaderV2",
                                                               true);

    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;
    ScopedChangeStreamReaderBuilderMock readerBuilder(
        std::make_unique<ChangeStreamReaderBuilderMock>());

    // We enable the 'showExpandedEvents' flag to avoid injecting an additional $match stage which
    // filters out newly added events.
    const std::vector<BSONObj> rawPipeline = {
        BSON("$changeStream" << BSON("showExpandedEvents" << true << "version" << "v2")),
    };

    auto pipeline = buildTestPipelineForCollection(rawPipeline);

    assertStagesNameOrder(std::move(pipeline),
                          {"$_internalChangeStreamOplogMatch",
                           "$_internalChangeStreamUnwindTransaction",
                           "$_internalChangeStreamTransform",
                           "$_internalChangeStreamCheckInvalidate",
                           "$_internalChangeStreamInjectControlEvents",
                           "$_internalChangeStreamCheckResumability",
                           "$_internalChangeStreamHandleTopologyChangeV2"});
}

//
// Tests the stages in a basic database-level v2 change stream without any additional pipeline
// steps.
//
TEST_F(ChangeStreamStageTest, BasicDatabaseChangeStreamV2StagesOrder) {
    unittest::ServerParameterGuard preciseShardTargetingEnabler(
        "featureFlagChangeStreamPreciseShardTargeting", true);
    unittest::ServerParameterGuard changeStreamReaderV2Enabler("featureFlagChangeStreamReaderV2",
                                                               true);

    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;
    ScopedChangeStreamReaderBuilderMock readerBuilder(
        std::make_unique<ChangeStreamReaderBuilderMock>());

    // We enable the 'showExpandedEvents' flag to avoid injecting an additional $match stage which
    // filters out newly added events.
    const std::vector<BSONObj> rawPipeline = {
        BSON("$changeStream" << BSON("showExpandedEvents" << true << "version" << "v2")),
    };

    auto pipeline = buildTestPipelineForDatabase(rawPipeline);

    assertStagesNameOrder(std::move(pipeline),
                          {"$_internalChangeStreamOplogMatch",
                           "$_internalChangeStreamUnwindTransaction",
                           "$_internalChangeStreamTransform",
                           "$_internalChangeStreamCheckInvalidate",
                           "$_internalChangeStreamInjectControlEvents",
                           "$_internalChangeStreamCheckResumability",
                           "$_internalChangeStreamHandleTopologyChangeV2"});
}

//
// Tests the stages in a basic all-cluster v2 change stream without any additional pipeline steps.
//
TEST_F(ChangeStreamStageTest, BasicAllClusterChangeStreamV2StagesOrder) {
    unittest::ServerParameterGuard preciseShardTargetingEnabler(
        "featureFlagChangeStreamPreciseShardTargeting", true);
    unittest::ServerParameterGuard changeStreamReaderV2Enabler("featureFlagChangeStreamReaderV2",
                                                               true);

    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;
    ScopedChangeStreamReaderBuilderMock readerBuilder(
        std::make_unique<ChangeStreamReaderBuilderMock>());

    // We enable the 'showExpandedEvents' flag to avoid injecting an additional $match stage which
    // filters out newly added events.
    const std::vector<BSONObj> rawPipeline = {
        BSON("$changeStream" << BSON("showExpandedEvents" << true << "version" << "v2"
                                                          << "allChangesForCluster" << true)),
    };

    auto pipeline = buildTestPipelineForCluster(rawPipeline);

    assertStagesNameOrder(std::move(pipeline),
                          {"$_internalChangeStreamOplogMatch",
                           "$_internalChangeStreamUnwindTransaction",
                           "$_internalChangeStreamTransform",
                           "$_internalChangeStreamInjectControlEvents",
                           "$_internalChangeStreamCheckResumability",
                           "$_internalChangeStreamHandleTopologyChangeV2"});
}

//
// Tests that the single '$match' gets promoted before the
// '$_internalChangeStreamHandleTopologyChange'.
//
TEST_F(ChangeStreamStageTest, ChangeStreamWithSingleMatch) {
    // We enable the 'showExpandedEvents' flag to avoid injecting an additional $match stage which
    // filters out newly added events.
    const std::vector<BSONObj> rawPipeline = {
        kShowExpandedEventsSpec,
        fromjson("{$match: {operationType: 'insert'}}"),
    };

    auto pipeline = buildTestPipelineForCollection(rawPipeline);

    assertStagesNameOrder(std::move(pipeline),
                          {"$_internalChangeStreamOplogMatch",
                           "$_internalChangeStreamUnwindTransaction",
                           "$_internalChangeStreamTransform",
                           "$_internalChangeStreamCheckInvalidate",
                           "$_internalChangeStreamCheckResumability",
                           "$match",
                           "$_internalChangeStreamHandleTopologyChange"});
}

//
// Tests that the single '$match' gets promoted before the
// '$_internalChangeStreamHandleTopologyChange' in a v2 change stream.
//
TEST_F(ChangeStreamStageTest, ChangeStreamV2WithSingleMatch) {
    unittest::ServerParameterGuard preciseShardTargetingEnabler(
        "featureFlagChangeStreamPreciseShardTargeting", true);
    unittest::ServerParameterGuard changeStreamReaderV2Enabler("featureFlagChangeStreamReaderV2",
                                                               true);

    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;
    ScopedChangeStreamReaderBuilderMock readerBuilder(
        std::make_unique<ChangeStreamReaderBuilderMock>());

    // We enable the 'showExpandedEvents' flag to avoid injecting an additional $match stage which
    // filters out newly added events.
    const std::vector<BSONObj> rawPipeline = {
        BSON("$changeStream" << BSON("showExpandedEvents" << true << "version" << "v2")),
        fromjson("{$match: {operationType: 'insert'}}"),
    };

    auto pipeline = buildTestPipelineForCollection(rawPipeline);

    assertStagesNameOrder(std::move(pipeline),
                          {"$_internalChangeStreamOplogMatch",
                           "$_internalChangeStreamUnwindTransaction",
                           "$_internalChangeStreamTransform",
                           "$_internalChangeStreamCheckInvalidate",
                           "$_internalChangeStreamInjectControlEvents",
                           "$_internalChangeStreamCheckResumability",
                           "$match",
                           "$_internalChangeStreamHandleTopologyChangeV2"});
}

//
// Tests that multiple '$match' gets merged and promoted before the
// '$_internalChangeStreamHandleTopologyChange'.
//
TEST_F(ChangeStreamStageTest, ChangeStreamWithMultipleMatch) {
    // We enable the 'showExpandedEvents' flag to avoid injecting an additional $match stage which
    // filters out newly added events.
    const std::vector<BSONObj> rawPipeline = {kShowExpandedEventsSpec,
                                              fromjson("{$match: {operationType: 'insert'}}"),
                                              fromjson("{$match: {operationType: 'delete'}}")};

    auto pipeline = buildTestPipelineForCollection(rawPipeline);

    assertStagesNameOrder(std::move(pipeline),
                          {"$_internalChangeStreamOplogMatch",
                           "$_internalChangeStreamUnwindTransaction",
                           "$_internalChangeStreamTransform",
                           "$_internalChangeStreamCheckInvalidate",
                           "$_internalChangeStreamCheckResumability",
                           "$match",
                           "$_internalChangeStreamHandleTopologyChange"});
}

//
// Tests that multiple '$match' gets merged and promoted before the
// '$_internalChangeStreamHandleTopologyChange' in a v2 change stream.
//
TEST_F(ChangeStreamStageTest, ChangeStreamV2WithMultipleMatch) {
    unittest::ServerParameterGuard preciseShardTargetingEnabler(
        "featureFlagChangeStreamPreciseShardTargeting", true);
    unittest::ServerParameterGuard changeStreamReaderV2Enabler("featureFlagChangeStreamReaderV2",
                                                               true);

    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;
    ScopedChangeStreamReaderBuilderMock readerBuilder(
        std::make_unique<ChangeStreamReaderBuilderMock>());

    // We enable the 'showExpandedEvents' flag to avoid injecting an additional $match stage which
    // filters out newly added events.
    const std::vector<BSONObj> rawPipeline = {
        BSON("$changeStream" << BSON("showExpandedEvents" << true << "version" << "v2")),
        fromjson("{$match: {operationType: 'insert'}}"),
        fromjson("{$match: {operationType: 'delete'}}")};

    auto pipeline = buildTestPipelineForCollection(rawPipeline);

    assertStagesNameOrder(std::move(pipeline),
                          {"$_internalChangeStreamOplogMatch",
                           "$_internalChangeStreamUnwindTransaction",
                           "$_internalChangeStreamTransform",
                           "$_internalChangeStreamCheckInvalidate",
                           "$_internalChangeStreamInjectControlEvents",
                           "$_internalChangeStreamCheckResumability",
                           "$match",
                           "$_internalChangeStreamHandleTopologyChangeV2"});
}

//
// Tests that multiple '$match' gets merged and promoted before the
// '$_internalChangeStreamHandleTopologyChange' when resume token is present.
//
TEST_F(ChangeStreamStageTest, ChangeStreamWithMultipleMatchAndResumeToken) {
    // We enable the 'showExpandedEvents' flag to avoid injecting an additional $match stage which
    // filters out newly added events.
    const std::vector<BSONObj> rawPipeline = {
        BSON("$changeStream"
             << BSON("resumeAfter"
                     << makeResumeToken(
                            kDefaultTs, testUuid(), Value(), DSChangeStream::kDropCollectionOpType)
                     << DocumentSourceChangeStreamSpec::kShowExpandedEventsFieldName << true)),
        BSON("$match" << BSON("operationType" << "insert")),
        BSON("$match" << BSON("operationType" << "insert"))};

    auto pipeline = buildTestPipelineForCollection(rawPipeline);

    assertStagesNameOrder(std::move(pipeline),
                          {"$_internalChangeStreamOplogMatch",
                           "$_internalChangeStreamUnwindTransaction",
                           "$_internalChangeStreamTransform",
                           "$_internalChangeStreamCheckInvalidate",
                           "$_internalChangeStreamCheckResumability",
                           "$match",
                           "$_internalChangeStreamHandleTopologyChange",
                           "$_internalChangeStreamEnsureResumeTokenPresent"});
}

// A high-water-mark start has no event to find, so it gets the resume stage only on a router and
// only when the stream is opted in to 'showErrorsAsEvents'.
TEST_F(ChangeStreamStageTest, EnsureResumeTokenPresentOnHighWaterMarkStartOnlyOnOptedInRouter) {
    unittest::ServerParameterGuard flagEnabler("featureFlagChangeStreamEmitErrorEvents", true);

    auto hasEnsureStage = [&](bool inRouter, bool showErrorsAsEvents) {
        auto expCtx = getExpCtx();
        expCtx->setNamespaceString(NamespaceString::createNamespaceString_forTest("a.collection"));
        expCtx->setInRouter(inRouter);
        BSONObj spec =
            BSON("$changeStream" << (showErrorsAsEvents
                                         ? BSON("showErrorsAsEvents"
                                                << true << "startAtOperationTime" << kDefaultTs)
                                         : BSON("startAtOperationTime" << kDefaultTs)));
        auto pipeline =
            pipeline_factory::makePipeline({spec}, expCtx, pipeline_factory::kOptionsMinimal);
        for (const auto& source : pipeline->getSources()) {
            if (source->getSourceName() == "$_internalChangeStreamEnsureResumeTokenPresent") {
                return true;
            }
        }
        return false;
    };

    ASSERT_TRUE(hasEnsureStage(true /* inRouter */, true /* showErrorsAsEvents */));
    ASSERT_FALSE(hasEnsureStage(true /* inRouter */, false /* showErrorsAsEvents */));
    ASSERT_FALSE(hasEnsureStage(false /* inRouter */, true /* showErrorsAsEvents */));
    ASSERT_FALSE(hasEnsureStage(false /* inRouter */, false /* showErrorsAsEvents */));
}

// Resuming from an event, every stream keeps the check-resumability stage and gets the
// ensure-resume-token-present stage, whether or not it is opted in to 'showErrorsAsEvents'.
TEST_F(ChangeStreamStageTest, CheckResumabilityAndEnsureStagesAlwaysPresentOnResume) {
    unittest::ServerParameterGuard flagEnabler("featureFlagChangeStreamEmitErrorEvents", true);
    const auto resumeToken =
        makeResumeToken(kDefaultTs, testUuid(), Value(), DSChangeStream::kDropCollectionOpType);

    auto hasStage = [&](bool inRouter, bool showErrorsAsEvents, std::string_view stageName) {
        auto expCtx = getExpCtx();
        expCtx->setNamespaceString(NamespaceString::createNamespaceString_forTest("a.collection"));
        expCtx->setInRouter(inRouter);
        BSONObj spec = BSON("$changeStream"
                            << (showErrorsAsEvents ? BSON("showErrorsAsEvents"
                                                          << true << "resumeAfter" << resumeToken)
                                                   : BSON("resumeAfter" << resumeToken)));
        auto pipeline =
            pipeline_factory::makePipeline({spec}, expCtx, pipeline_factory::kOptionsMinimal);
        for (const auto& source : pipeline->getSources()) {
            if (source->getSourceName() == stageName) {
                return true;
            }
        }
        return false;
    };

    constexpr auto kCheck = "$_internalChangeStreamCheckResumability"sv;
    constexpr auto kEnsure = "$_internalChangeStreamEnsureResumeTokenPresent"sv;
    for (bool inRouter : {false, true}) {
        for (bool showErrorsAsEvents : {false, true}) {
            ASSERT_TRUE(hasStage(inRouter, showErrorsAsEvents, kCheck))
                << "inRouter: " << inRouter << ", showErrorsAsEvents: " << showErrorsAsEvents;
            ASSERT_TRUE(hasStage(inRouter, showErrorsAsEvents, kEnsure))
                << "inRouter: " << inRouter << ", showErrorsAsEvents: " << showErrorsAsEvents;
        }
    }
}

//
// Tests that multiple '$match' gets merged and promoted before the
// '$_internalChangeStreamHandleTopologyChange' in a v2 change stream when resume token is present.
//
TEST_F(ChangeStreamStageTest, ChangeStreamV2WithMultipleMatchAndResumeToken) {
    unittest::ServerParameterGuard preciseShardTargetingEnabler(
        "featureFlagChangeStreamPreciseShardTargeting", true);
    unittest::ServerParameterGuard changeStreamReaderV2Enabler("featureFlagChangeStreamReaderV2",
                                                               true);

    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;
    ScopedChangeStreamReaderBuilderMock readerBuilder(
        std::make_unique<ChangeStreamReaderBuilderMock>());

    // We enable the 'showExpandedEvents' flag to avoid injecting an additional $match stage which
    // filters out newly added events.
    const std::vector<BSONObj> rawPipeline = {
        BSON("$changeStream" << BSON(
                 "version"
                 << "v2" << "resumeAfter"
                 << makeResumeToken(
                        kDefaultTs, testUuid(), Value(), DSChangeStream::kDropCollectionOpType)
                 << DocumentSourceChangeStreamSpec::kShowExpandedEventsFieldName << true)),
        BSON("$match" << BSON("operationType" << "insert")),
        BSON("$match" << BSON("operationType" << "insert"))};

    auto pipeline = buildTestPipelineForCollection(rawPipeline);

    assertStagesNameOrder(std::move(pipeline),
                          {"$_internalChangeStreamOplogMatch",
                           "$_internalChangeStreamUnwindTransaction",
                           "$_internalChangeStreamTransform",
                           "$_internalChangeStreamCheckInvalidate",
                           "$_internalChangeStreamInjectControlEvents",
                           "$_internalChangeStreamCheckResumability",
                           "$match",
                           "$_internalChangeStreamHandleTopologyChangeV2",
                           "$_internalChangeStreamEnsureResumeTokenPresent"});
}

//
// Tests that the single '$project' gets promoted before the
// '$_internalChangeStreamHandleTopologyChange'.
//
TEST_F(ChangeStreamStageTest, ChangeStreamWithSingleProject) {
    // We enable the 'showExpandedEvents' flag to avoid injecting an additional $match stage which
    // filters out newly added events.
    const std::vector<BSONObj> rawPipeline = {kShowExpandedEventsSpec,
                                              fromjson("{$project: {operationType: 1}}")};

    auto pipeline = buildTestPipelineForCollection(rawPipeline);

    assertStagesNameOrder(std::move(pipeline),
                          {"$_internalChangeStreamOplogMatch",
                           "$_internalChangeStreamUnwindTransaction",
                           "$_internalChangeStreamTransform",
                           "$_internalChangeStreamCheckInvalidate",
                           "$_internalChangeStreamCheckResumability",
                           "$project",
                           "$_internalChangeStreamHandleTopologyChange"});
}

//
// Tests that the single '$project' gets promoted before the
// '$_internalChangeStreamHandleTopologyChange' in a v2 change stream.
//
TEST_F(ChangeStreamStageTest, ChangeStreamV2WithSingleProject) {
    unittest::ServerParameterGuard preciseShardTargetingEnabler(
        "featureFlagChangeStreamPreciseShardTargeting", true);
    unittest::ServerParameterGuard changeStreamReaderV2Enabler("featureFlagChangeStreamReaderV2",
                                                               true);

    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;
    ScopedChangeStreamReaderBuilderMock readerBuilder(
        std::make_unique<ChangeStreamReaderBuilderMock>());

    // We enable the 'showExpandedEvents' flag to avoid injecting an additional $match stage which
    // filters out newly added events.
    const std::vector<BSONObj> rawPipeline = {
        BSON("$changeStream" << BSON("showExpandedEvents" << true << "version" << "v2")),
        fromjson("{$project: {operationType: 1}}")};

    auto pipeline = buildTestPipelineForCollection(rawPipeline);

    assertStagesNameOrder(std::move(pipeline),
                          {"$_internalChangeStreamOplogMatch",
                           "$_internalChangeStreamUnwindTransaction",
                           "$_internalChangeStreamTransform",
                           "$_internalChangeStreamCheckInvalidate",
                           "$_internalChangeStreamInjectControlEvents",
                           "$_internalChangeStreamCheckResumability",
                           "$project",
                           "$_internalChangeStreamHandleTopologyChangeV2"});
}

//
// Tests that multiple '$project' gets promoted before the
// '$_internalChangeStreamHandleTopologyChange'.
//
TEST_F(ChangeStreamStageTest, ChangeStreamWithMultipleProject) {
    // We enable the 'showExpandedEvents' flag to avoid injecting an additional $match stage which
    // filters out newly added events.
    const std::vector<BSONObj> rawPipeline = {kShowExpandedEventsSpec,
                                              fromjson("{$project: {operationType: 1}}"),
                                              fromjson("{$project: {fullDocument: 1}}")};

    auto pipeline = buildTestPipelineForCollection(rawPipeline);

    assertStagesNameOrder(std::move(pipeline),
                          {"$_internalChangeStreamOplogMatch",
                           "$_internalChangeStreamUnwindTransaction",
                           "$_internalChangeStreamTransform",
                           "$_internalChangeStreamCheckInvalidate",
                           "$_internalChangeStreamCheckResumability",
                           "$project",
                           "$project",
                           "$_internalChangeStreamHandleTopologyChange"});
}

//
// Tests that multiple '$project' gets promoted before the
// '$_internalChangeStreamHandleTopologyChangeV2'.
//
TEST_F(ChangeStreamStageTest, ChangeStreamV2WithMultipleProject) {
    unittest::ServerParameterGuard preciseShardTargetingEnabler(
        "featureFlagChangeStreamPreciseShardTargeting", true);
    unittest::ServerParameterGuard changeStreamReaderV2Enabler("featureFlagChangeStreamReaderV2",
                                                               true);

    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;
    ScopedChangeStreamReaderBuilderMock readerBuilder(
        std::make_unique<ChangeStreamReaderBuilderMock>());

    // We enable the 'showExpandedEvents' flag to avoid injecting an additional $match stage which
    // filters out newly added events.
    const std::vector<BSONObj> rawPipeline = {
        BSON("$changeStream" << BSON("showExpandedEvents" << true << "version" << "v2")),
        fromjson("{$project: {operationType: 1}}"),
        fromjson("{$project: {fullDocument: 1}}")};

    auto pipeline = buildTestPipelineForCollection(rawPipeline);

    assertStagesNameOrder(std::move(pipeline),
                          {"$_internalChangeStreamOplogMatch",
                           "$_internalChangeStreamUnwindTransaction",
                           "$_internalChangeStreamTransform",
                           "$_internalChangeStreamCheckInvalidate",
                           "$_internalChangeStreamInjectControlEvents",
                           "$_internalChangeStreamCheckResumability",
                           "$project",
                           "$project",
                           "$_internalChangeStreamHandleTopologyChangeV2"});
}

//
// Tests that multiple '$project' gets promoted before the
// '$_internalChangeStreamHandleTopologyChange' if resume token is present.
//
TEST_F(ChangeStreamStageTest, ChangeStreamWithMultipleProjectAndResumeToken) {
    // We enable the 'showExpandedEvents' flag to avoid injecting an additional $match stage which
    // filters out newly added events.
    const std::vector<BSONObj> rawPipeline = {
        BSON("$changeStream"
             << BSON("resumeAfter"
                     << makeResumeToken(
                            kDefaultTs, testUuid(), Value(), DSChangeStream::kDropCollectionOpType)
                     << DocumentSourceChangeStreamSpec::kShowExpandedEventsFieldName << true)),
        BSON("$project" << BSON("operationType" << 1)),
        BSON("$project" << BSON("fullDocument" << 1))};

    auto pipeline = buildTestPipelineForCollection(rawPipeline);

    assertStagesNameOrder(std::move(pipeline),
                          {"$_internalChangeStreamOplogMatch",
                           "$_internalChangeStreamUnwindTransaction",
                           "$_internalChangeStreamTransform",
                           "$_internalChangeStreamCheckInvalidate",
                           "$_internalChangeStreamCheckResumability",
                           "$project",
                           "$project",
                           "$_internalChangeStreamHandleTopologyChange",
                           "$_internalChangeStreamEnsureResumeTokenPresent"});
}

//
// Tests that a '$project' followed by a '$match' gets optimized and they get promoted before
// the '$_internalChangeStreamHandleTopologyChange'.
//
TEST_F(ChangeStreamStageTest, ChangeStreamWithProjectMatchAndResumeToken) {
    // We enable the 'showExpandedEvents' flag to avoid injecting an additional $match stage which
    // filters out newly added events.
    const std::vector<BSONObj> rawPipeline = {
        BSON("$changeStream"
             << BSON("resumeAfter"
                     << makeResumeToken(
                            kDefaultTs, testUuid(), Value(), DSChangeStream::kDropCollectionOpType)
                     << DocumentSourceChangeStreamSpec::kShowExpandedEventsFieldName << true)),
        BSON("$project" << BSON("operationType" << 1)),
        BSON("$match" << BSON("operationType" << "insert"))};

    auto pipeline = buildTestPipelineForCollection(rawPipeline);

    assertStagesNameOrder(std::move(pipeline),
                          {"$_internalChangeStreamOplogMatch",
                           "$_internalChangeStreamUnwindTransaction",
                           "$_internalChangeStreamTransform",
                           "$_internalChangeStreamCheckInvalidate",
                           "$_internalChangeStreamCheckResumability",
                           "$match",
                           "$project",
                           "$_internalChangeStreamHandleTopologyChange",
                           "$_internalChangeStreamEnsureResumeTokenPresent"});
}

//
// Tests that the single '$unset' gets promoted before the
// '$_internalChangeStreamHandleTopologyChange' as '$project'.
//
TEST_F(ChangeStreamStageTest, ChangeStreamWithSingleUnset) {
    // We enable the 'showExpandedEvents' flag to avoid injecting an additional $match stage which
    // filters out newly added events.
    const std::vector<BSONObj> rawPipeline = {kShowExpandedEventsSpec,
                                              fromjson("{$unset: 'operationType'}")};

    auto pipeline = buildTestPipelineForCollection(rawPipeline);

    assertStagesNameOrder(std::move(pipeline),
                          {"$_internalChangeStreamOplogMatch",
                           "$_internalChangeStreamUnwindTransaction",
                           "$_internalChangeStreamTransform",
                           "$_internalChangeStreamCheckInvalidate",
                           "$_internalChangeStreamCheckResumability",
                           "$project",
                           "$_internalChangeStreamHandleTopologyChange"});
}

//
// Tests that multiple '$unset' gets promoted before the
// '$_internalChangeStreamHandleTopologyChange' as '$project'.
//
TEST_F(ChangeStreamStageTest, ChangeStreamWithMultipleUnset) {
    // We enable the 'showExpandedEvents' flag to avoid injecting an additional $match stage which
    // filters out newly added events.
    const std::vector<BSONObj> rawPipeline = {kShowExpandedEventsSpec,
                                              fromjson("{$unset: 'operationType'}"),
                                              fromjson("{$unset: 'fullDocument'}")};

    auto pipeline = buildTestPipelineForCollection(rawPipeline);

    assertStagesNameOrder(std::move(pipeline),
                          {"$_internalChangeStreamOplogMatch",
                           "$_internalChangeStreamUnwindTransaction",
                           "$_internalChangeStreamTransform",
                           "$_internalChangeStreamCheckInvalidate",
                           "$_internalChangeStreamCheckResumability",
                           // The two '$unset' stages are coalesced.
                           "$project",
                           "$_internalChangeStreamHandleTopologyChange"});
}

//
// Tests that the '$unset' gets promoted before the '$_internalChangeStreamHandleTopologyChange' as
// '$project' even if resume token is present.
//
TEST_F(ChangeStreamStageTest, ChangeStreamWithUnsetAndResumeToken) {
    // We enable the 'showExpandedEvents' flag to avoid injecting an additional $match stage which
    // filters out newly added events.
    const std::vector<BSONObj> rawPipeline = {
        BSON("$changeStream"
             << BSON("resumeAfter"
                     << makeResumeToken(
                            kDefaultTs, testUuid(), Value(), DSChangeStream::kDropCollectionOpType)
                     << DocumentSourceChangeStreamSpec::kShowExpandedEventsFieldName << true)),
        BSON("$unset" << "operationType")};

    auto pipeline = buildTestPipelineForCollection(rawPipeline);

    assertStagesNameOrder(std::move(pipeline),
                          {"$_internalChangeStreamOplogMatch",
                           "$_internalChangeStreamUnwindTransaction",
                           "$_internalChangeStreamTransform",
                           "$_internalChangeStreamCheckInvalidate",
                           "$_internalChangeStreamCheckResumability",
                           "$project",
                           "$_internalChangeStreamHandleTopologyChange",
                           "$_internalChangeStreamEnsureResumeTokenPresent"});
}

//
// Tests that the single'$addFields' gets promoted before the
// '$_internalChangeStreamHandleTopologyChange'.
//
TEST_F(ChangeStreamStageTest, ChangeStreamWithSingleAddFields) {
    // We enable the 'showExpandedEvents' flag to avoid injecting an additional $match stage which
    // filters out newly added events.
    const std::vector<BSONObj> rawPipeline = {kShowExpandedEventsSpec,
                                              fromjson("{$addFields: {stockPrice: 100}}")};

    auto pipeline = buildTestPipelineForCollection(rawPipeline);

    assertStagesNameOrder(std::move(pipeline),
                          {"$_internalChangeStreamOplogMatch",
                           "$_internalChangeStreamUnwindTransaction",
                           "$_internalChangeStreamTransform",
                           "$_internalChangeStreamCheckInvalidate",
                           "$_internalChangeStreamCheckResumability",
                           "$addFields",
                           "$_internalChangeStreamHandleTopologyChange"});
}

//
// Tests that multiple '$addFields' gets promoted before the
// '$_internalChangeStreamHandleTopologyChange'.
//
TEST_F(ChangeStreamStageTest, ChangeStreamWithMultipleAddFields) {
    // We enable the 'showExpandedEvents' flag to avoid injecting an additional $match stage which
    // filters out newly added events.
    const std::vector<BSONObj> rawPipeline = {kShowExpandedEventsSpec,
                                              fromjson("{$addFields: {stockPrice: 100}}"),
                                              fromjson("{$addFields: {quarter: 'Q1'}}")};

    auto pipeline = buildTestPipelineForCollection(rawPipeline);

    assertStagesNameOrder(std::move(pipeline),
                          {"$_internalChangeStreamOplogMatch",
                           "$_internalChangeStreamUnwindTransaction",
                           "$_internalChangeStreamTransform",
                           "$_internalChangeStreamCheckInvalidate",
                           "$_internalChangeStreamCheckResumability",
                           "$addFields",
                           "$addFields",
                           "$_internalChangeStreamHandleTopologyChange"});
}

//
// Tests that the '$addFields' gets promoted before the '$_internalChangeStreamHandleTopologyChange'
// if resume token is present.
//
TEST_F(ChangeStreamStageTest, ChangeStreamWithAddFieldsAndResumeToken) {
    // We enable the 'showExpandedEvents' flag to avoid injecting an additional $match stage which
    // filters out newly added events.
    const std::vector<BSONObj> rawPipeline = {
        BSON("$changeStream"
             << BSON("resumeAfter"
                     << makeResumeToken(
                            kDefaultTs, testUuid(), Value(), DSChangeStream::kDropCollectionOpType)
                     << DocumentSourceChangeStreamSpec::kShowExpandedEventsFieldName << true)),
        BSON("$addFields" << BSON("stockPrice" << 100))};

    auto pipeline = buildTestPipelineForCollection(rawPipeline);

    assertStagesNameOrder(std::move(pipeline),
                          {"$_internalChangeStreamOplogMatch",
                           "$_internalChangeStreamUnwindTransaction",
                           "$_internalChangeStreamTransform",
                           "$_internalChangeStreamCheckInvalidate",
                           "$_internalChangeStreamCheckResumability",
                           "$addFields",
                           "$_internalChangeStreamHandleTopologyChange",
                           "$_internalChangeStreamEnsureResumeTokenPresent"});
}

//
// Tests that the single '$set' gets promoted before the
// '$_internalChangeStreamHandleTopologyChange'.
//
TEST_F(ChangeStreamStageTest, ChangeStreamWithSingleSet) {
    // We enable the 'showExpandedEvents' flag to avoid injecting an additional $match stage which
    // filters out newly added events.
    const std::vector<BSONObj> rawPipeline = {kShowExpandedEventsSpec,
                                              fromjson("{$set: {stockPrice: 100}}")};

    auto pipeline = buildTestPipelineForCollection(rawPipeline);

    assertStagesNameOrder(std::move(pipeline),
                          {"$_internalChangeStreamOplogMatch",
                           "$_internalChangeStreamUnwindTransaction",
                           "$_internalChangeStreamTransform",
                           "$_internalChangeStreamCheckInvalidate",
                           "$_internalChangeStreamCheckResumability",
                           "$set",
                           "$_internalChangeStreamHandleTopologyChange"});
}

//
// Tests that multiple '$set' gets promoted before the '$_internalChangeStreamHandleTopologyChange'.
//
TEST_F(ChangeStreamStageTest, ChangeStreamWithMultipleSet) {
    // We enable the 'showExpandedEvents' flag to avoid injecting an additional $match stage which
    // filters out newly added events.
    const std::vector<BSONObj> rawPipeline = {kShowExpandedEventsSpec,
                                              fromjson("{$set: {stockPrice: 100}}"),
                                              fromjson("{$set: {quarter: 'Q1'}}")};

    auto pipeline = buildTestPipelineForCollection(rawPipeline);

    assertStagesNameOrder(std::move(pipeline),
                          {"$_internalChangeStreamOplogMatch",
                           "$_internalChangeStreamUnwindTransaction",
                           "$_internalChangeStreamTransform",
                           "$_internalChangeStreamCheckInvalidate",
                           "$_internalChangeStreamCheckResumability",
                           "$set",
                           "$set",
                           "$_internalChangeStreamHandleTopologyChange"});
}

//
// Tests that the '$set' gets promoted before the '$_internalChangeStreamHandleTopologyChange' if
// resume token is present.
//
TEST_F(ChangeStreamStageTest, ChangeStreamWithSetAndResumeToken) {
    // We enable the 'showExpandedEvents' flag to avoid injecting an additional $match stage which
    // filters out newly added events.
    const std::vector<BSONObj> rawPipeline = {
        BSON("$changeStream"
             << BSON("resumeAfter"
                     << makeResumeToken(
                            kDefaultTs, testUuid(), Value(), DSChangeStream::kDropCollectionOpType)
                     << DocumentSourceChangeStreamSpec::kShowExpandedEventsFieldName << true)),
        BSON("$set" << BSON("stockPrice" << 100))};

    auto pipeline = buildTestPipelineForCollection(rawPipeline);

    assertStagesNameOrder(std::move(pipeline),
                          {"$_internalChangeStreamOplogMatch",
                           "$_internalChangeStreamUnwindTransaction",
                           "$_internalChangeStreamTransform",
                           "$_internalChangeStreamCheckInvalidate",
                           "$_internalChangeStreamCheckResumability",
                           "$set",
                           "$_internalChangeStreamHandleTopologyChange",
                           "$_internalChangeStreamEnsureResumeTokenPresent"});
}

//
// Tests that the single '$replaceRoot' gets promoted before the
// '$_internalChangeStreamHandleTopologyChange'.
//
TEST_F(ChangeStreamStageTest, ChangeStreamWithSingleReplaceRoot) {
    // We enable the 'showExpandedEvents' flag to avoid injecting an additional $match stage which
    // filters out newly added events.
    const std::vector<BSONObj> rawPipeline = {
        kShowExpandedEventsSpec, fromjson("{$replaceRoot: {newRoot: '$fullDocument'}}")};

    auto pipeline = buildTestPipelineForCollection(rawPipeline);

    assertStagesNameOrder(std::move(pipeline),
                          {"$_internalChangeStreamOplogMatch",
                           "$_internalChangeStreamUnwindTransaction",
                           "$_internalChangeStreamTransform",
                           "$_internalChangeStreamCheckInvalidate",
                           "$_internalChangeStreamCheckResumability",
                           "$replaceRoot",
                           "$_internalChangeStreamHandleTopologyChange"});
}

//
// Tests that the '$replaceRoot' gets promoted before the
// '$_internalChangeStreamHandleTopologyChange' if resume token is present.
//
TEST_F(ChangeStreamStageTest, ChangeStreamWithReplaceRootAndResumeToken) {
    // We enable the 'showExpandedEvents' flag to avoid injecting an additional $match stage which
    // filters out newly added events.
    const std::vector<BSONObj> rawPipeline = {
        BSON("$changeStream"
             << BSON("resumeAfter"
                     << makeResumeToken(
                            kDefaultTs, testUuid(), Value(), DSChangeStream::kDropCollectionOpType)
                     << DocumentSourceChangeStreamSpec::kShowExpandedEventsFieldName << true)),
        BSON("$replaceRoot" << BSON("newRoot" << "$fullDocument"))};

    auto pipeline = buildTestPipelineForCollection(rawPipeline);

    assertStagesNameOrder(std::move(pipeline),
                          {"$_internalChangeStreamOplogMatch",
                           "$_internalChangeStreamUnwindTransaction",
                           "$_internalChangeStreamTransform",
                           "$_internalChangeStreamCheckInvalidate",
                           "$_internalChangeStreamCheckResumability",
                           "$replaceRoot",
                           "$_internalChangeStreamHandleTopologyChange",
                           "$_internalChangeStreamEnsureResumeTokenPresent"});
}

//
// Tests that the single '$replaceWith' gets promoted before the
// '$_internalChangeStreamHandleTopologyChange' as '$replaceRoot'.
//
TEST_F(ChangeStreamStageTest, ChangeStreamWithSingleReplaceWith) {
    // We enable the 'showExpandedEvents' flag to avoid injecting an additional $match stage which
    // filters out newly added events.
    const std::vector<BSONObj> rawPipeline = {kShowExpandedEventsSpec,
                                              fromjson("{$replaceWith: '$fullDocument'}")};

    auto pipeline = buildTestPipelineForCollection(rawPipeline);

    assertStagesNameOrder(std::move(pipeline),
                          {"$_internalChangeStreamOplogMatch",
                           "$_internalChangeStreamUnwindTransaction",
                           "$_internalChangeStreamTransform",
                           "$_internalChangeStreamCheckInvalidate",
                           "$_internalChangeStreamCheckResumability",
                           "$replaceRoot",
                           "$_internalChangeStreamHandleTopologyChange"});
}

//
// Tests that the '$replaceWith' gets promoted before the
// '$_internalChangeStreamHandleTopologyChange' if resume token is present as '$replaceRoot'.
//
TEST_F(ChangeStreamStageTest, ChangeStreamWithReplaceWithAndResumeToken) {
    // We enable the 'showExpandedEvents' flag to avoid injecting an additional $match stage which
    // filters out newly added events.
    const std::vector<BSONObj> rawPipeline = {
        BSON("$changeStream"
             << BSON("resumeAfter"
                     << makeResumeToken(
                            kDefaultTs, testUuid(), Value(), DSChangeStream::kDropCollectionOpType)
                     << DocumentSourceChangeStreamSpec::kShowExpandedEventsFieldName << true)),
        BSON("$replaceWith" << "$fullDocument")};

    auto pipeline = buildTestPipelineForCollection(rawPipeline);

    assertStagesNameOrder(std::move(pipeline),
                          {"$_internalChangeStreamOplogMatch",
                           "$_internalChangeStreamUnwindTransaction",
                           "$_internalChangeStreamTransform",
                           "$_internalChangeStreamCheckInvalidate",
                           "$_internalChangeStreamCheckResumability",
                           "$replaceRoot",
                           "$_internalChangeStreamHandleTopologyChange",
                           "$_internalChangeStreamEnsureResumeTokenPresent"});
}

//
//  Tests that when 'showExpandedEvents' is true, we do not inject any additional stages.
//
TEST_F(ChangeStreamStageTest, ChangeStreamWithShowExpandedEventsTrueDoesNotInjectMatchStage) {
    const std::vector<BSONObj> rawPipeline = {kShowExpandedEventsSpec};

    auto pipeline = buildTestPipelineForCollection(rawPipeline);

    assertStagesNameOrder(std::move(pipeline),
                          {"$_internalChangeStreamOplogMatch",
                           "$_internalChangeStreamUnwindTransaction",
                           "$_internalChangeStreamTransform",
                           "$_internalChangeStreamCheckInvalidate",
                           "$_internalChangeStreamCheckResumability",
                           "$_internalChangeStreamHandleTopologyChange"});
}

//
// Tests that when 'showExpandedEvents' is unset, we inject an additional $match stage and promote
// it before the '$_internalChangeStreamHandleTopologyChange'.
//
TEST_F(ChangeStreamStageTest, ChangeStreamWithShowExpandedEventsFalseInjectsMatchStage) {
    const std::vector<BSONObj> rawPipeline = {kDefaultSpec};

    auto pipeline = buildTestPipelineForCollection(rawPipeline);

    assertStagesNameOrder(std::move(pipeline),
                          {"$_internalChangeStreamOplogMatch",
                           "$_internalChangeStreamUnwindTransaction",
                           "$_internalChangeStreamTransform",
                           "$_internalChangeStreamCheckInvalidate",
                           "$_internalChangeStreamCheckResumability",
                           "$match",
                           "$_internalChangeStreamHandleTopologyChange"});
}

//
// Tests that when 'showExpandedEvents' is false, the injected match stage gets merged with the user
// match stage and gets promoted before the '$_internalChangeStreamHandleTopologyChange'.
//
TEST_F(ChangeStreamStageTest, ChangeStreamWithShowExpandedEventsFalseAndUserMatch) {
    const std::vector<BSONObj> rawPipeline = {
        fromjson("{$changeStream: {showExpandedEvents: false}}"),
        BSON("$match" << BSON("operationType" << "insert"))};

    auto pipeline = buildTestPipelineForCollection(rawPipeline);

    assertStagesNameOrder(std::move(pipeline),
                          {"$_internalChangeStreamOplogMatch",
                           "$_internalChangeStreamUnwindTransaction",
                           "$_internalChangeStreamTransform",
                           "$_internalChangeStreamCheckInvalidate",
                           "$_internalChangeStreamCheckResumability",
                           "$match",
                           "$_internalChangeStreamHandleTopologyChange"});
}

//
// Tests that when 'showExpandedEvents' is false, the injected match stage can be merged with the
// user match stage and can be promoted before the user '$project' and
// '$_internalChangeStreamHandleTopologyChange'.
//
TEST_F(ChangeStreamStageTest, ChangeStreamWithShowExpandedEventsFalseAndUserProjectMatch) {
    const std::vector<BSONObj> rawPipeline = {
        fromjson("{$changeStream: {showExpandedEvents: false}}"),
        BSON("$project" << BSON("operationType" << 1)),
        BSON("$match" << BSON("operationType" << "insert")),
    };

    auto pipeline = buildTestPipelineForCollection(rawPipeline);

    assertStagesNameOrder(std::move(pipeline),
                          {"$_internalChangeStreamOplogMatch",
                           "$_internalChangeStreamUnwindTransaction",
                           "$_internalChangeStreamTransform",
                           "$_internalChangeStreamCheckInvalidate",
                           "$_internalChangeStreamCheckResumability",
                           "$match",
                           "$project",
                           "$_internalChangeStreamHandleTopologyChange"});
}

//
// Tests that when all allowed stages are included along with the resume token, the final
// pipeline gets optimized.
//
TEST_F(ChangeStreamStageTest, ChangeStreamWithAllStagesAndResumeToken) {
    // We enable the 'showExpandedEvents' flag to avoid injecting an additional $match stage which
    // filters out newly added events.
    const std::vector<BSONObj> rawPipeline = {
        BSON("$changeStream"
             << BSON("resumeAfter"
                     << makeResumeToken(
                            kDefaultTs, testUuid(), Value(), DSChangeStream::kDropCollectionOpType)
                     << DocumentSourceChangeStreamSpec::kShowExpandedEventsFieldName << true)),
        BSON("$project" << BSON("operationType" << 1)),
        BSON("$unset" << "_id"),
        BSON("$addFields" << BSON("stockPrice" << 100)),
        BSON("$set" << BSON("fullDocument.stockPrice" << 100)),
        BSON("$match" << BSON("operationType" << "insert")),
        BSON("$replaceRoot" << BSON("newRoot" << "$fullDocument")),
        BSON("$replaceWith" << "fullDocument.stockPrice")};

    auto pipeline = buildTestPipelineForCollection(rawPipeline);

    assertStagesNameOrder(std::move(pipeline),
                          {"$_internalChangeStreamOplogMatch",
                           "$_internalChangeStreamUnwindTransaction",
                           "$_internalChangeStreamTransform",
                           "$_internalChangeStreamCheckInvalidate",
                           "$_internalChangeStreamCheckResumability",
                           "$match",
                           "$project",
                           "$project",
                           "$addFields",
                           "$set",
                           "$replaceRoot",
                           "$replaceRoot",
                           "$_internalChangeStreamHandleTopologyChange",
                           "$_internalChangeStreamEnsureResumeTokenPresent"});
}

BSONObj makeAnOplogEntry(const Timestamp& ts, Document docKey) {
    const auto uuid = testUuid();

    auto updateField = change_stream_test_helper::makeOplogEntry(
        repl::OpTypeEnum::kUpdate,                                 // op type
        change_stream_test_helper::nss,                            // namespace
        BSON("$v" << 2 << "diff" << BSON("u" << BSON("y" << 2))),  // o
        uuid,                                                      // uuid
        boost::none,                                               // fromMigrate
        docKey.toBson(),                                           // o2
        repl::OpTime(ts, 1));                                      // opTime
    return updateField.getEntry().toBSON();
}

using MultiTokenFormatVersionTest = ChangeStreamStageTest;

TEST_F(MultiTokenFormatVersionTest, CanResumeFromV2Token) {
    const auto beforeResumeTs = Timestamp(100, 1);
    const auto resumeTs = Timestamp(100, 2);
    const auto afterResumeTs = Timestamp(100, 3);
    const auto uuid = testUuid();

    const auto lowerDocumentKey = Document{{"x", 1}, {"y", 0}};
    const auto midDocumentKey = Document{{"x", 1}, {"y", 1}};
    const auto higherDocumentKey = Document{{"x", 1}, {"y", 2}};

    auto oplogBeforeResumeTime = makeAnOplogEntry(beforeResumeTs, midDocumentKey);
    auto oplogAtResumeTimeLowerDocKey = makeAnOplogEntry(resumeTs, lowerDocumentKey);
    auto oplogResumeTime = makeAnOplogEntry(resumeTs, midDocumentKey);
    auto oplogAtResumeTimeHigherDocKey = makeAnOplogEntry(resumeTs, higherDocumentKey);
    auto oplogAfterResumeTime = makeAnOplogEntry(afterResumeTs, midDocumentKey);

    // Create a resume token matching the 'oplogResumeTime' above.
    ResumeTokenData resumeToken{
        resumeTs, 2 /* version */, 0, uuid, "update"sv, Value(midDocumentKey), Value()};

    // Create a change stream spec that resumes after 'resumeToken'.
    const auto spec =
        BSON("$changeStream" << BSON("resumeAfter" << ResumeToken(resumeToken).toBSON()));

    // Make a pipeline from this spec and seed it with the oplog entries in order.
    auto execPipeline = makeExecPipeline({oplogBeforeResumeTime,
                                          oplogAtResumeTimeLowerDocKey,
                                          oplogResumeTime,
                                          oplogAtResumeTimeHigherDocKey,
                                          oplogAfterResumeTime},
                                         spec);
    auto lastStage = execPipeline->getStages().back();

    // The stream will swallow everything up to and including the resume token. The first event we
    // get back has the same clusterTime as the resume token, and should therefore use the client
    // token's version, which is 2. Similarly, the eventIdentifier should use the v2 token format.
    auto next = lastStage->getNext();
    ASSERT(next.isAdvanced());
    const auto sameTsResumeToken =
        ResumeToken::parse(next.releaseDocument()["_id"].getDocument()).getData();
    ASSERT_EQ(sameTsResumeToken.clusterTime, resumeTs);
    ASSERT_EQ(sameTsResumeToken.version, 2);
    ASSERT_VALUE_EQ(
        sameTsResumeToken.eventIdentifier,
        Value(Document{{"operationType", "update"sv}, {"documentKey", higherDocumentKey}}));

    // The next event has a clusterTime later than the resume point, and should therefore start
    // using the default token version, which is 2.
    next = lastStage->getNext();
    ASSERT(next.isAdvanced());
    const auto afterResumeTsResumeToken =
        ResumeToken::parse(next.releaseDocument()["_id"].getDocument()).getData();
    ASSERT_EQ(afterResumeTsResumeToken.clusterTime, afterResumeTs);
    ASSERT_EQ(afterResumeTsResumeToken.version, ResumeTokenData::kDefaultTokenVersion);
    ASSERT_VALUE_EQ(
        afterResumeTsResumeToken.eventIdentifier,
        Value(Document{{"operationType", "update"sv}, {"documentKey", midDocumentKey}}));

    // Verify that no other events are returned.
    next = lastStage->getNext();
    ASSERT_FALSE(next.isAdvanced());
}

TEST_F(MultiTokenFormatVersionTest, CanResumeFromV1Token) {
    const auto beforeResumeTs = Timestamp(100, 1);
    const auto resumeTs = Timestamp(100, 2);
    const auto afterResumeTs = Timestamp(100, 3);
    const auto uuid = testUuid();

    const auto lowerDocumentKey = Document{{"x", 1}, {"y", 0}};
    const auto midDocumentKey = Document{{"x", 1}, {"y", 1}};
    const auto higherDocumentKey = Document{{"x", 1}, {"y", 2}};

    auto oplogBeforeResumeTime = makeAnOplogEntry(beforeResumeTs, midDocumentKey);
    auto oplogAtResumeTimeLowerDocKey = makeAnOplogEntry(resumeTs, lowerDocumentKey);
    auto oplogResumeTime = makeAnOplogEntry(resumeTs, midDocumentKey);
    auto oplogAtResumeTimeHigherDocKey = makeAnOplogEntry(resumeTs, higherDocumentKey);
    auto oplogAfterResumeTime = makeAnOplogEntry(afterResumeTs, midDocumentKey);

    // Create a resume token matching the 'oplogResumeTime' above.
    ResumeTokenData resumeToken{
        resumeTs, 1 /* version */, 0, uuid, "update"sv, Value(midDocumentKey), Value()};

    // Create a change stream spec that resumes after 'resumeToken'.
    const auto spec =
        BSON("$changeStream" << BSON("resumeAfter" << ResumeToken(resumeToken).toBSON()));

    // Make a pipeline from this spec and seed it with the oplog entries in order.
    auto execPipeline = makeExecPipeline({oplogBeforeResumeTime,
                                          oplogAtResumeTimeLowerDocKey,
                                          oplogResumeTime,
                                          oplogAtResumeTimeHigherDocKey,
                                          oplogAfterResumeTime},
                                         spec);
    auto lastStage = execPipeline->getStages().back();

    // The stream will swallow everything up to and including the resume token. The first event we
    // get back has the same clusterTime as the resume token, and should therefore use the client
    // token's version, which is 1. Similarly, the eventIdentifier should use the v1 token format.
    auto next = lastStage->getNext();
    ASSERT(next.isAdvanced());
    const auto sameTsResumeToken =
        ResumeToken::parse(next.releaseDocument()["_id"].getDocument()).getData();
    ASSERT_EQ(sameTsResumeToken.clusterTime, resumeTs);
    ASSERT_EQ(sameTsResumeToken.version, 1);
    ASSERT_VALUE_EQ(sameTsResumeToken.eventIdentifier, Value(higherDocumentKey));

    // The next event has a clusterTime later than the resume point, and should therefore start
    // using the default token version.
    next = lastStage->getNext();
    ASSERT(next.isAdvanced());
    const auto afterResumeTsResumeToken =
        ResumeToken::parse(next.releaseDocument()["_id"].getDocument()).getData();
    ASSERT_EQ(afterResumeTsResumeToken.clusterTime, afterResumeTs);
    ASSERT_EQ(afterResumeTsResumeToken.version, ResumeTokenData::kDefaultTokenVersion);
    ASSERT_VALUE_EQ(
        afterResumeTsResumeToken.eventIdentifier,
        Value(Document{{"operationType", "update"sv}, {"documentKey", midDocumentKey}}));

    // Verify that no other events are returned.
    next = lastStage->getNext();
    ASSERT_FALSE(next.isAdvanced());
}

TEST_F(MultiTokenFormatVersionTest, CanResumeFromV1HighWaterMark) {
    const auto beforeResumeTs = Timestamp(100, 1);
    const auto resumeTs = Timestamp(100, 2);
    const auto afterResumeTs = Timestamp(100, 3);

    const auto documentKey = Document{{"x", 1}, {"y", 1}};
    const auto higherDocumentKey = Document{{"x", 1}, {"y", 2}};

    auto oplogBeforeResumeTime = makeAnOplogEntry(beforeResumeTs, documentKey);
    auto firstOplogAtResumeTime = makeAnOplogEntry(resumeTs, documentKey);
    auto secondOplogAtResumeTime = makeAnOplogEntry(resumeTs, higherDocumentKey);
    auto oplogAfterResumeTime = makeAnOplogEntry(afterResumeTs, documentKey);

    // Create a v2 high water mark token which sorts immediately before 'firstOplogAtResumeTime'.
    ResumeTokenData resumeToken = ResumeToken::makeHighWaterMarkToken(resumeTs, 2).getData();
    resumeToken.version = 1;
    auto expCtx = getExpCtxRaw();
    expCtx->setNamespaceString(NamespaceString::makeCollectionlessAggregateNSS(
        DatabaseName::createDatabaseName_forTest(boost::none, "unittests")));

    // Create a change stream spec that resumes after 'resumeToken'.
    const auto spec =
        BSON("$changeStream" << BSON("resumeAfter" << ResumeToken(resumeToken).toBSON()));

    // Make a pipeline from this spec and seed it with the oplog entries in order.
    auto execPipeline = makeExecPipeline({oplogBeforeResumeTime,
                                          firstOplogAtResumeTime,
                                          secondOplogAtResumeTime,
                                          oplogAfterResumeTime},
                                         spec);

    // The high water mark token should be order ahead of every other entry with the same
    // clusterTime. So we should see both entries that match the resumeToken's clusterTime.
    // Even though the high watermark token has version 1, the resulting events should have
    // the default resume token version.
    auto lastStage = execPipeline->getStages().back();
    auto next = lastStage->getNext();
    ASSERT(next.isAdvanced());
    const auto sameTsResumeToken1 =
        ResumeToken::parse(next.releaseDocument()["_id"].getDocument()).getData();
    ASSERT_EQ(sameTsResumeToken1.clusterTime, resumeTs);
    ASSERT_EQ(sameTsResumeToken1.version, 2);
    ASSERT_VALUE_EQ(sameTsResumeToken1.eventIdentifier,
                    Value(Document{{"operationType", "update"sv}, {"documentKey", documentKey}}));

    next = lastStage->getNext();
    ASSERT(next.isAdvanced());
    const auto sameTsResumeToken2 =
        ResumeToken::parse(next.releaseDocument()["_id"].getDocument()).getData();
    ASSERT_EQ(sameTsResumeToken2.clusterTime, resumeTs);
    ASSERT_EQ(sameTsResumeToken2.version, 2);
    ASSERT_VALUE_EQ(
        sameTsResumeToken2.eventIdentifier,
        Value(Document{{"operationType", "update"sv}, {"documentKey", higherDocumentKey}}));

    // The resumeToken after the current clusterTime should start using the default version, and
    // corresponding 'eventIdentifier' format.
    next = lastStage->getNext();
    ASSERT(next.isAdvanced());
    const auto afterResumeTsResumeToken =
        ResumeToken::parse(next.releaseDocument()["_id"].getDocument()).getData();
    ASSERT_EQ(afterResumeTsResumeToken.clusterTime, afterResumeTs);
    ASSERT_EQ(afterResumeTsResumeToken.version, ResumeTokenData::kDefaultTokenVersion);
    ASSERT_VALUE_EQ(afterResumeTsResumeToken.eventIdentifier,
                    Value(Document{{"operationType", "update"sv}, {"documentKey", documentKey}}));

    // Verify that no other events are returned.
    next = lastStage->getNext();
    ASSERT_FALSE(next.isAdvanced());
}

TEST_F(ChangeStreamStageTestNoSetup, DocumentSourceChangeStreamAddPostImageEmptyForQueryStats) {
    auto spec = DocumentSourceChangeStreamSpec();
    spec.setFullDocument(FullDocumentModeEnum::kUpdateLookup);

    auto docSource = DocumentSourceChangeStreamAddPostImage::create(getExpCtx(), spec);

    ASSERT_BSONOBJ_EQ_AUTO(  // NOLINT
        R"({"$_internalChangeStreamAddPostImage":{"fullDocument":"updateLookup"}})",
        docSource->serialize().getDocument().toBson());

    auto opts = query_shape::SerializationOptions{
        .literalPolicy = query_shape::LiteralSerializationPolicy::kToRepresentativeParseableValue};
    ASSERT(docSource->serialize(opts).missing());
}

TEST_F(ChangeStreamStageTestNoSetup, DocumentSourceChangeStreamAddPreImageEmptyForQueryStats) {
    auto docSource = DocumentSourceChangeStreamAddPreImage{
        getExpCtx(), FullDocumentBeforeChangeModeEnum::kWhenAvailable};

    ASSERT_BSONOBJ_EQ_AUTO(  // NOLINT
        R"({
            "$_internalChangeStreamAddPreImage": {
                "fullDocumentBeforeChange": "whenAvailable"
            }
        })",
        docSource.serialize().getDocument().toBson());


    auto opts = query_shape::SerializationOptions{
        .literalPolicy = query_shape::LiteralSerializationPolicy::kToRepresentativeParseableValue};
    ASSERT(docSource.serialize(opts).missing());
}

TEST_F(ChangeStreamStageTestNoSetup, DocumentSourceChangeStreamCheckInvalidateEmptyForQueryStats) {
    DocumentSourceChangeStreamSpec spec;
    spec.setResumeAfter(
        ResumeToken::parse(makeResumeToken(Timestamp(),
                                           testConstUuid,
                                           BSON("_id" << 1 << "x" << 2),
                                           DocumentSourceChangeStream::kInsertOpType,
                                           ResumeTokenData::kFromInvalidate)));

    auto docSource = DocumentSourceChangeStreamCheckInvalidate::create(getExpCtx(), spec);

    ASSERT_BSONOBJ_EQ_AUTO(  // NOLINT
        R"({
            "$_internalChangeStreamCheckInvalidate": {
                "startAfterInvalidate": {
                    "_data": "8200000000000000002B042C0100296F5A10046948DF8014BD4E0488427668D9C001F5463C6F7065726174696F6E54797065003C696E736572740046646F63756D656E744B657900461E5F6964002B021E78002B04000004"
                }
            }
        })",
        docSource->serialize().getDocument().toBson());

    auto opts = query_shape::SerializationOptions{
        .literalPolicy = query_shape::LiteralSerializationPolicy::kToRepresentativeParseableValue};
    ASSERT(docSource->serialize(opts).missing());
}

TEST_F(ChangeStreamStageTestNoSetup,
       DocumentSourceChangeStreamCheckResumabilityEmptyForQueryStats) {
    DocumentSourceChangeStreamSpec spec;
    spec.setResumeAfter(
        ResumeToken::parse(makeResumeToken(Timestamp(),
                                           testConstUuid,
                                           BSON("_id" << 1 << "x" << 2),
                                           DocumentSourceChangeStream::kInsertOpType)));

    auto docSource = DocumentSourceChangeStreamCheckResumability::create(getExpCtx(), spec);

    ASSERT_BSONOBJ_EQ_AUTO(  // NOLINT
        R"({
            "$_internalChangeStreamCheckResumability": {
                "resumeToken": {
                    "_data": "8200000000000000002B042C0100296E5A10046948DF8014BD4E0488427668D9C001F5463C6F7065726174696F6E54797065003C696E736572740046646F63756D656E744B657900461E5F6964002B021E78002B04000004"
                }
            }
        })",
        docSource->serialize().getDocument().toBson());

    auto opts = query_shape::SerializationOptions{
        .literalPolicy = query_shape::LiteralSerializationPolicy::kToRepresentativeParseableValue};
    ASSERT(docSource->serialize(opts).missing());
}

TEST_F(ChangeStreamStageTestNoSetup,
       DocumentSourceChangeStreamEnsureResumeTokenPresentEmptyForQueryStats) {
    DocumentSourceChangeStreamSpec spec;
    spec.setResumeAfter(
        ResumeToken::parse(makeResumeToken(Timestamp(),
                                           testConstUuid,
                                           BSON("_id" << 1 << "x" << 2),
                                           DocumentSourceChangeStream::kInsertOpType)));

    auto docSource = DocumentSourceChangeStreamEnsureResumeTokenPresent::create(getExpCtx(), spec);

    ASSERT_BSONOBJ_EQ_AUTO(  // NOLINT
        R"({
            "$_internalChangeStreamEnsureResumeTokenPresent": {
                "resumeToken": {
                    "_data": "8200000000000000002B042C0100296E5A10046948DF8014BD4E0488427668D9C001F5463C6F7065726174696F6E54797065003C696E736572740046646F63756D656E744B657900461E5F6964002B021E78002B04000004"
                }
            }
        })",
        docSource->serialize().getDocument().toBson());

    auto opts = query_shape::SerializationOptions{
        .literalPolicy = query_shape::LiteralSerializationPolicy::kToRepresentativeParseableValue};
    ASSERT(docSource->serialize(opts).missing());
}

TEST_F(ChangeStreamStageTestNoSetup,
       DocumentSourceChangeStreamHandleTopologyChangeEmptyForQueryStats) {
    auto docSource = DocumentSourceChangeStreamHandleTopologyChange::create(getExpCtx());

    ASSERT_BSONOBJ_EQ_AUTO(  // NOLINT
        R"({"$_internalChangeStreamHandleTopologyChange":{}})",
        docSource->serialize().getDocument().toBson());

    auto opts = query_shape::SerializationOptions{
        .literalPolicy = query_shape::LiteralSerializationPolicy::kToRepresentativeParseableValue};
    ASSERT(docSource->serialize(opts).missing());
}

TEST_F(ChangeStreamStageTestNoSetup, RedactDocumentSourceChangeStreamSplitLargeEvent) {
    DocumentSourceChangeStreamSpec spec;
    spec.setResumeAfter(
        ResumeToken::parse(makeResumeToken(Timestamp(),
                                           testConstUuid,
                                           BSON("_id" << 1 << "x" << 2),
                                           DocumentSourceChangeStream::kInsertOpType)));

    auto docSource = DocumentSourceChangeStreamSplitLargeEvent::create(getExpCtx(), spec);

    ASSERT_BSONOBJ_EQ_AUTO(  // NOLINT
        R"({"$changeStreamSplitLargeEvent":{}})",
        docSource->serialize().getDocument().toBson());
    ASSERT_BSONOBJ_EQ_AUTO(  // NOLINT
        R"({"$changeStreamSplitLargeEvent":{}})",
        redact(*docSource));
}

TEST_F(ChangeStreamStageTestNoSetup, RedactDocumentSourceChangeStreamTransform) {
    DocumentSourceChangeStreamSpec spec;
    spec.setResumeAfter(
        ResumeToken::parse(makeResumeToken(Timestamp(),
                                           testConstUuid,
                                           BSON("_id" << 1 << "x" << 2),
                                           DocumentSourceChangeStream::kInsertOpType)));

    auto docSource = DocumentSourceChangeStreamTransform::create(getExpCtx(), spec);

    ASSERT_BSONOBJ_EQ_AUTO(  // NOLINT
        R"({
            "$_internalChangeStreamTransform": {
                "resumeAfter": {
                    "_data": "8200000000000000002B042C0100296E5A10046948DF8014BD4E0488427668D9C001F5463C6F7065726174696F6E54797065003C696E736572740046646F63756D656E744B657900461E5F6964002B021E78002B04000004"
                },
                "fullDocument": "default",
                "fullDocumentBeforeChange": "off"
            }
        })",
        docSource->serialize().getDocument().toBson());

    ASSERT_BSONOBJ_EQ_AUTO(  // NOLINT
        R"({
            "$changeStream": {
                "resumeAfter": {
                    "_data": "?string"
                },
                "fullDocument": "default",
                "fullDocumentBeforeChange": "off"
            }
        })",
        redact(*docSource));

    ASSERT_BSONOBJ_EQ_AUTO(  // NOLINT
        R"({
            "$changeStream": {
                "resumeAfter": {
                    "_data": "8200000000000000002B0229296E04"
                },
                "fullDocument": "default",
                "fullDocumentBeforeChange": "off"
            }
        })",
        docSource
            ->serialize(query_shape::SerializationOptions{
                .literalPolicy =
                    query_shape::LiteralSerializationPolicy::kToRepresentativeParseableValue})
            .getDocument()
            .toBson());
}


TEST_F(ChangeStreamStageTestNoSetup, RedactDocumentSourceChangeStreamTransformMoreFields) {
    DocumentSourceChangeStreamSpec spec;
    spec.setStartAfter(
        ResumeToken::parse(makeResumeToken(Timestamp(),
                                           testConstUuid,
                                           BSON("_id" << 1 << "x" << 2),
                                           DocumentSourceChangeStream::kInsertOpType)));
    spec.setFullDocument(FullDocumentModeEnum::kRequired);
    spec.setFullDocumentBeforeChange(FullDocumentBeforeChangeModeEnum::kWhenAvailable);
    spec.setShowExpandedEvents(true);

    auto docSource = DocumentSourceChangeStreamTransform::create(getExpCtx(), spec);

    ASSERT_BSONOBJ_EQ_AUTO(  // NOLINT
        R"({
            "$_internalChangeStreamTransform": {
                "startAfter": {
                    "_data": "8200000000000000002B042C0100296E5A10046948DF8014BD4E0488427668D9C001F5463C6F7065726174696F6E54797065003C696E736572740046646F63756D656E744B657900461E5F6964002B021E78002B04000004"
                },
                "fullDocument": "required",
                "fullDocumentBeforeChange": "whenAvailable",
                "showExpandedEvents": true
            }
        })",
        docSource->serialize().getDocument().toBson());
    ASSERT_BSONOBJ_EQ_AUTO(  // NOLINT
        R"({
                "$changeStream": {
                    "startAfter": {
                        "_data": "?string"
                    },
                    "fullDocument": "required",
                    "fullDocumentBeforeChange": "whenAvailable",
                    "showExpandedEvents": true
                }
            })",
        redact(*docSource));

    ASSERT_BSONOBJ_EQ_AUTO(  // NOLINT
        R"({
                "$changeStream": {
                    "startAfter": {
                        "_data": "8200000000000000002B0229296E04"
                    },
                    "fullDocument": "required",
                    "fullDocumentBeforeChange": "whenAvailable",
                    "showExpandedEvents": true
                }
            })",
        docSource
            ->serialize(query_shape::SerializationOptions{
                .literalPolicy =
                    query_shape::LiteralSerializationPolicy::kToRepresentativeParseableValue})
            .getDocument()
            .toBson());
}

// For DocumentSource types which contain an arbitrarily internal
// MatchExpression, we don't want match the entire structure. This
// assertion allows us to check some basic structure.
void assertRedactedMatchExpressionContainsOperatorsAndRedactedFieldPaths(BSONElement el) {
    // Walk the redacted BSON and assert that we have some ops and
    // redacted field paths.
    auto opCount = 0;
    auto redactedFieldPaths = 0;
    while (true) {
        if (el.type() == BSONType::array) {
            auto array = el.Array();
            if (array.empty()) {
                break;
            }
            el = array[0];
        } else if (el.type() == BSONType::object) {
            auto obj = el.Obj();
            if (obj.begin() == obj.end()) {
                break;
            }
            el = obj.firstElement();

            // Field name should be an operator or a redacted field path.
            if (el.fieldName()[0] == '$') {
                opCount++;
            } else if (!strcmp(el.fieldName(), "$regularExpression")) {
                opCount++;
                // Skip $regularExpression.
                continue;
            } else {
                if (strstr(el.fieldName(), "HASH<") != el.fieldName()) {
                    FAIL(std::string("Expected redacted field path: ") + el.fieldName());
                }
                redactedFieldPaths++;
            }
        } else {
            break;
        }
    }

    ASSERT(opCount > 0);
    ASSERT(redactedFieldPaths > 0);
}

TEST_F(ChangeStreamStageTestNoSetup,
       DocumentSourceChangeStreamUnwindTransactionEmptyForQueryStats) {
    auto docSource = DocumentSourceChangeStreamUnwindTransaction::create(getExpCtx());

    auto opts = query_shape::SerializationOptions{
        .literalPolicy = query_shape::LiteralSerializationPolicy::kToRepresentativeParseableValue};
    ASSERT(docSource->serialize(opts).missing());
}

TEST_F(ChangeStreamStageTestNoSetup, DocumentSourceChangeStreamOplogMatchEmptyForQueryStats) {
    DocumentSourceChangeStreamSpec spec;
    spec.setResumeAfter(
        ResumeToken::parse(makeResumeToken(Timestamp(),
                                           testConstUuid,
                                           BSON("_id" << 1 << "x" << 2),
                                           DocumentSourceChangeStream::kInsertOpType)));

    auto docSource = DocumentSourceChangeStreamOplogMatch::create(getExpCtx(), spec);

    auto opts = query_shape::SerializationOptions{
        .literalPolicy = query_shape::LiteralSerializationPolicy::kToRepresentativeParseableValue};
    ASSERT(docSource->serialize(opts).missing());
}

// Change-stream option/scope usage metric tests

class ChangeStreamMetricsTest : public ChangeStreamStageTest {
protected:
    // Returns the current value of a metric nested under "metrics.changeStreams".
    // relPath: dot-separated path relative to "metrics.changeStreams",
    //          e.g. "option.showExpandedEvents" or "scope.cluster".
    static long long readCsMetric(std::string_view relPath) {
        BSONObjBuilder bob;
        globalMetricTreeSet()[ClusterRole::None].appendTo(bob);
        BSONObj root = bob.obj();  // Must outlive obj — embeddedObject() is a non-owning view.
        auto metricsEl = root["metrics"];
        if (metricsEl.eoo())
            return 0;
        auto csEl = metricsEl.embeddedObject()["changeStreams"];
        if (csEl.eoo())
            return 0;
        BSONObj obj = csEl.embeddedObject();
        while (true) {
            auto dot = relPath.find('.');
            if (dot == std::string_view::npos) {
                return obj[relPath].numberLong();
            }
            auto el = obj[relPath.substr(0, dot)];
            if (el.eoo())
                return 0;
            obj = el.embeddedObject();
            relPath = relPath.substr(dot + 1);
        }
    }

    static long long readCsMetric(ClusterRole role, std::string_view relPath) {
        BSONObjBuilder bob;
        globalMetricTreeSet()[role].appendTo(bob);
        BSONObj root = bob.obj();  // Must outlive obj — embeddedObject() is a non-owning view.
        auto metricsEl = root["metrics"];
        if (metricsEl.eoo())
            return 0;
        auto csEl = metricsEl.embeddedObject()["changeStreams"];
        if (csEl.eoo())
            return 0;
        BSONObj obj = csEl.embeddedObject();
        while (true) {
            auto dot = relPath.find('.');
            if (dot == std::string_view::npos) {
                return obj[relPath].numberLong();
            }
            auto el = obj[relPath.substr(0, dot)];
            if (el.eoo())
                return 0;
            obj = el.embeddedObject();
            relPath = relPath.substr(dot + 1);
        }
    }

    // Opens a $changeStream on mongod (inRouter must be false).
    void openOnMongod(const BSONObj& stageSpec) {
        getExpCtx()->setUpdateChangeStreamFeatureCounters(true);
        getExpCtx()->setInRouter(false);
        DocumentSourceChangeStream::createFromBson(stageSpec.firstElement(), getExpCtx());
    }

    void openOnMongos(const BSONObj& stageSpec) {
        getExpCtx()->setUpdateChangeStreamFeatureCounters(true);
        getExpCtx()->setInRouter(true);
        DocumentSourceChangeStream::createFromBson(stageSpec.firstElement(), getExpCtx());
    }
};

TEST_F(ChangeStreamMetricsTest, DoesNotCountOptionsTwiceInSameChangeStreamMongod) {
    const auto spec = BSON("$changeStream" << BSON("showExpandedEvents" << true));
    getExpCtx()->setInRouter(false);

    const long long before = readCsMetric("option.showExpandedEvents");
    DocumentSourceChangeStream::createFromBson(spec.firstElement(), getExpCtx());
    ASSERT_EQ(before + 1, readCsMetric("option.showExpandedEvents"));

    DocumentSourceChangeStream::createFromBson(spec.firstElement(), getExpCtx());
    ASSERT_EQ(before + 1, readCsMetric("option.showExpandedEvents"));
}

TEST_F(ChangeStreamMetricsTest, DoesNotCountOptionsTwiceInSameChangeStreamMongos) {
    const auto spec = BSON("$changeStream" << BSON("showExpandedEvents" << true));
    getExpCtx()->setInRouter(true);

    const long long before = readCsMetric("option.showExpandedEvents");
    DocumentSourceChangeStream::createFromBson(spec.firstElement(), getExpCtx());
    ASSERT_EQ(before + 1, readCsMetric("option.showExpandedEvents"));

    DocumentSourceChangeStream::createFromBson(spec.firstElement(), getExpCtx());
    ASSERT_EQ(before + 1, readCsMetric("option.showExpandedEvents"));
}

// Each boolean option counter increments by exactly 1 when the option is set to true.
TEST_F(ChangeStreamMetricsTest, BooleanOptionCountersIncrementOnTrue) {
    struct Case {
        std::string_view optionKey;
        std::string_view metricRelPath;
        // Extra options required for the option under test to be a legal combination, e.g.
        // 'matchCollectionUUIDForUpdateLookup' requires 'fullDocument: updateLookup'.
        BSONObj extraOptions = BSONObj();
    };
    const Case cases[] = {
        {"showExpandedEvents", "option.showExpandedEvents"},
        {"showMigrationEvents", "option.showMigrationEvents"},
        {"showSystemEvents", "option.showSystemEvents"},
        {"showRawUpdateDescription", "option.showRawUpdateDescription"},
        {"ignoreRemovedShards", "option.ignoreRemovedShards"},
        {"matchCollectionUUIDForUpdateLookup",
         "option.matchCollectionUUIDForUpdateLookup",
         BSON("fullDocument" << "updateLookup")},
    };
    for (const auto& c : cases) {
        // mongod
        {
            const long long before = readCsMetric(c.metricRelPath);
            openOnMongod(
                BSON("$changeStream" << BSON(c.optionKey << true).addFields(c.extraOptions)));
            ASSERT_EQ(before + 1, readCsMetric(c.metricRelPath)) << "option: " << c.optionKey;
        }

        // mongos
        {
            const long long before = readCsMetric(c.metricRelPath);
            openOnMongos(
                BSON("$changeStream" << BSON(c.optionKey << true).addFields(c.extraOptions)));
            ASSERT_EQ(before + 1, readCsMetric(c.metricRelPath)) << "option: " << c.optionKey;
        }
    }
}

// Boolean option counters do NOT increment when the option is explicitly set to false.
// This validates the .value_or(false) fix: boost::optional<bool>{false} must not be
// treated as truthy by the increment call.
TEST_F(ChangeStreamMetricsTest, BooleanOptionCountersDoNotIncrementWhenExplicitlyFalse) {
    struct Case {
        std::string_view optionKey;
        std::string_view metricRelPath;
    };
    const Case cases[] = {
        {"showExpandedEvents", "option.showExpandedEvents"},
        {"showMigrationEvents", "option.showMigrationEvents"},
        {"showSystemEvents", "option.showSystemEvents"},
        {"showRawUpdateDescription", "option.showRawUpdateDescription"},
        {"ignoreRemovedShards", "option.ignoreRemovedShards"},
        {"matchCollectionUUIDForUpdateLookup", "option.matchCollectionUUIDForUpdateLookup"},
    };
    for (const auto& c : cases) {
        // mongod
        {
            const long long before = readCsMetric(c.metricRelPath);
            openOnMongod(BSON("$changeStream" << BSON(c.optionKey << false)));
            ASSERT_EQ(before, readCsMetric(c.metricRelPath)) << "option: " << c.optionKey;
        }

        // mongos
        {
            const long long before = readCsMetric(c.metricRelPath);
            openOnMongos(BSON("$changeStream" << BSON(c.optionKey << false)));
            ASSERT_EQ(before, readCsMetric(c.metricRelPath)) << "option: " << c.optionKey;
        }
    }
}

// Boolean option counters do NOT increment when the option is omitted (default false).
TEST_F(ChangeStreamMetricsTest, BooleanOptionCountersDoNotIncrementWhenAbsentMongod) {
    struct Case {
        std::string_view metricRelPath;
    };
    const Case cases[] = {
        {"option.showExpandedEvents"},
        {"option.showMigrationEvents"},
        {"option.showSystemEvents"},
        {"option.showRawUpdateDescription"},
        {"option.ignoreRemovedShards"},
        {"option.matchCollectionUUIDForUpdateLookup"},
    };

    std::vector<long long> before;
    for (const auto& c : cases) {
        before.push_back(readCsMetric(c.metricRelPath));
    }

    openOnMongod(BSON("$changeStream" << BSONObj()));

    for (size_t i = 0; i < std::size(cases); ++i) {
        ASSERT_EQ(before[i], readCsMetric(cases[i].metricRelPath))
            << "metric: " << cases[i].metricRelPath;
    }
}

TEST_F(ChangeStreamMetricsTest, BooleanOptionCountersDoNotIncrementWhenAbsentMongos) {
    struct Case {
        std::string_view metricRelPath;
    };
    const Case cases[] = {
        {"option.showExpandedEvents"},
        {"option.showMigrationEvents"},
        {"option.showSystemEvents"},
        {"option.showRawUpdateDescription"},
        {"option.ignoreRemovedShards"},
        {"option.matchCollectionUUIDForUpdateLookup"},
    };

    std::vector<long long> before;
    for (const auto& c : cases) {
        before.push_back(readCsMetric(c.metricRelPath));
    }

    openOnMongos(BSON("$changeStream" << BSONObj()));

    for (size_t i = 0; i < std::size(cases); ++i) {
        ASSERT_EQ(before[i], readCsMetric(cases[i].metricRelPath))
            << "metric: " << cases[i].metricRelPath;
    }
}

// fullDocument counters: only non-default values (required / updateLookup / whenAvailable) count.
TEST_F(ChangeStreamMetricsTest, FullDocumentCountersIncrementForNonDefaultValues) {
    struct Case {
        std::string_view value;
        std::string_view metricRelPath;
    };
    const Case cases[] = {
        {"required", "option.fullDocument.required"},
        {"updateLookup", "option.fullDocument.updateLookup"},
        {"whenAvailable", "option.fullDocument.whenAvailable"},
    };
    for (const auto& c : cases) {
        // mongod
        {
            const long long before = readCsMetric(c.metricRelPath);
            openOnMongod(BSON("$changeStream" << BSON("fullDocument" << c.value)));
            ASSERT_EQ(before + 1, readCsMetric(c.metricRelPath)) << "fullDocument: " << c.value;
        }

        // mongos
        {
            const long long before = readCsMetric(c.metricRelPath);
            openOnMongos(BSON("$changeStream" << BSON("fullDocument" << c.value)));
            ASSERT_EQ(before + 1, readCsMetric(c.metricRelPath)) << "fullDocument: " << c.value;
        }
    }
}

// fullDocument=default does NOT count (it is the default value).
TEST_F(ChangeStreamMetricsTest, FullDocumentDefaultDoesNotCount) {
    // mongod
    {
        const long long beforeRequired = readCsMetric("option.fullDocument.required");
        const long long beforeLookup = readCsMetric("option.fullDocument.updateLookup");
        const long long beforeWhen = readCsMetric("option.fullDocument.whenAvailable");

        openOnMongod(BSON("$changeStream" << BSON("fullDocument" << "default")));

        ASSERT_EQ(beforeRequired, readCsMetric("option.fullDocument.required"));
        ASSERT_EQ(beforeLookup, readCsMetric("option.fullDocument.updateLookup"));
        ASSERT_EQ(beforeWhen, readCsMetric("option.fullDocument.whenAvailable"));
    }

    // mongos
    {
        const long long beforeRequired = readCsMetric("option.fullDocument.required");
        const long long beforeLookup = readCsMetric("option.fullDocument.updateLookup");
        const long long beforeWhen = readCsMetric("option.fullDocument.whenAvailable");

        openOnMongos(BSON("$changeStream" << BSON("fullDocument" << "default")));

        ASSERT_EQ(beforeRequired, readCsMetric("option.fullDocument.required"));
        ASSERT_EQ(beforeLookup, readCsMetric("option.fullDocument.updateLookup"));
        ASSERT_EQ(beforeWhen, readCsMetric("option.fullDocument.whenAvailable"));
    }
}

// fullDocumentBeforeChange counters: required and whenAvailable count; off does not.
TEST_F(ChangeStreamMetricsTest, FullDocumentBeforeChangeCountersIncrementForNonDefaultValues) {
    struct Case {
        std::string_view value;
        std::string_view metricRelPath;
    };
    const Case cases[] = {
        {"required", "option.fullDocumentBeforeChange.required"},
        {"whenAvailable", "option.fullDocumentBeforeChange.whenAvailable"},
    };
    for (const auto& c : cases) {
        // mongod
        {
            const long long before = readCsMetric(c.metricRelPath);
            openOnMongod(BSON("$changeStream" << BSON("fullDocumentBeforeChange" << c.value)));
            ASSERT_EQ(before + 1, readCsMetric(c.metricRelPath))
                << "fullDocumentBeforeChange: " << c.value;
        }

        // mongos
        {
            const long long before = readCsMetric(c.metricRelPath);
            openOnMongos(BSON("$changeStream" << BSON("fullDocumentBeforeChange" << c.value)));
            ASSERT_EQ(before + 1, readCsMetric(c.metricRelPath))
                << "fullDocumentBeforeChange: " << c.value;
        }
    }
}

// fullDocumentBeforeChange=off does NOT count (it is the default value).
TEST_F(ChangeStreamMetricsTest, FullDocumentBeforeChangeOffDoesNotCount) {
    // mongod
    {
        const long long beforeRequired = readCsMetric("option.fullDocumentBeforeChange.required");
        const long long beforeWhen = readCsMetric("option.fullDocumentBeforeChange.whenAvailable");

        openOnMongod(BSON("$changeStream" << BSON("fullDocumentBeforeChange" << "off")));

        ASSERT_EQ(beforeRequired, readCsMetric("option.fullDocumentBeforeChange.required"));
        ASSERT_EQ(beforeWhen, readCsMetric("option.fullDocumentBeforeChange.whenAvailable"));
    }

    // mongos
    {
        const long long beforeRequired = readCsMetric("option.fullDocumentBeforeChange.required");
        const long long beforeWhen = readCsMetric("option.fullDocumentBeforeChange.whenAvailable");

        openOnMongos(BSON("$changeStream" << BSON("fullDocumentBeforeChange" << "off")));

        ASSERT_EQ(beforeRequired, readCsMetric("option.fullDocumentBeforeChange.required"));
        ASSERT_EQ(beforeWhen, readCsMetric("option.fullDocumentBeforeChange.whenAvailable"));
    }
}

// resumeAfter and startAfter counters increment when the options are user-provided.
TEST_F(ChangeStreamMetricsTest, ResumeTokenOptionsIncrementCounters) {
    // Build a high-water-mark resume token valid for resumeAfter.
    auto resumeToken = ResumeToken::makeHighWaterMarkToken(kDefaultTs, 2);

    // mongod
    {
        const long long beforeResume = readCsMetric("option.resumeAfter");
        openOnMongod(BSON("$changeStream" << BSON("resumeAfter" << resumeToken.toBSON())));
        ASSERT_EQ(beforeResume + 1, readCsMetric("option.resumeAfter"));

        const long long beforeStart = readCsMetric("option.startAfter");
        openOnMongod(BSON("$changeStream" << BSON("startAfter" << resumeToken.toBSON())));
        ASSERT_EQ(beforeStart + 1, readCsMetric("option.startAfter"));
    }

    // mongos
    {
        const long long beforeResume = readCsMetric("option.resumeAfter");
        openOnMongos(BSON("$changeStream" << BSON("resumeAfter" << resumeToken.toBSON())));
        ASSERT_EQ(beforeResume + 1, readCsMetric("option.resumeAfter"));

        const long long beforeStart = readCsMetric("option.startAfter");
        openOnMongos(BSON("$changeStream" << BSON("startAfter" << resumeToken.toBSON())));
        ASSERT_EQ(beforeStart + 1, readCsMetric("option.startAfter"));
    }
}

// startAtOperationTime counter increments when the user sets it, but NOT when the system
// auto-sets it because no resume point was specified.
TEST_F(ChangeStreamMetricsTest, StartAtOperationTimeOnlyCountsUserProvidedValue) {
    // mongod
    {
        const long long before = readCsMetric("option.startAtOperationTime");

        // User-provided startAtOperationTime: should count.
        openOnMongod(BSON("$changeStream" << BSON("startAtOperationTime" << Timestamp(100, 1))));
        ASSERT_EQ(before + 1, readCsMetric("option.startAtOperationTime"));

        // No resume option at all: system auto-sets startAtOperationTime; should NOT count.
        const long long afterUserSet = readCsMetric("option.startAtOperationTime");
        openOnMongod(BSON("$changeStream" << BSONObj()));
        ASSERT_EQ(afterUserSet, readCsMetric("option.startAtOperationTime"));
    }

    // mongos
    {
        const long long before = readCsMetric("option.startAtOperationTime");

        // User-provided startAtOperationTime: should count.
        openOnMongos(BSON("$changeStream" << BSON("startAtOperationTime" << Timestamp(100, 1))));
        ASSERT_EQ(before + 1, readCsMetric("option.startAtOperationTime"));

        // No resume option at all: system auto-sets startAtOperationTime; should NOT count.
        const long long afterUserSet = readCsMetric("option.startAtOperationTime");
        openOnMongos(BSON("$changeStream" << BSONObj()));
        ASSERT_EQ(afterUserSet, readCsMetric("option.startAtOperationTime"));
    }
}

// Scope counters: collection, database, and cluster all increment correctly.
TEST_F(ChangeStreamMetricsTest, ScopeCounters) {
    const auto collectionNss =
        NamespaceString::createNamespaceString_forTest("unittests"sv, "change_stream");
    const auto databaseNss = NamespaceString::makeCollectionlessAggregateNSS(
        NamespaceString::createNamespaceString_forTest("unittests"sv).dbName());
    const auto adminNss = NamespaceString::makeCollectionlessAggregateNSS(DatabaseName::kAdmin);

    // mongod
    {
        // Collection scope.
        getExpCtx()->setNamespaceString(collectionNss);
        const long long beforeColl = readCsMetric("scope.collection");
        openOnMongod(BSON("$changeStream" << BSONObj()));
        ASSERT_EQ(beforeColl + 1, readCsMetric("scope.collection"));

        // Database scope.
        getExpCtx()->setNamespaceString(databaseNss);
        const long long beforeDb = readCsMetric("scope.db");
        openOnMongod(BSON("$changeStream" << BSONObj()));
        ASSERT_EQ(beforeDb + 1, readCsMetric("scope.db"));

        // Cluster scope: admin db with allChangesForCluster=true.
        getExpCtx()->setNamespaceString(adminNss);
        const long long beforeCluster = readCsMetric("scope.cluster");
        openOnMongod(BSON("$changeStream" << BSON("allChangesForCluster" << true)));
        ASSERT_EQ(beforeCluster + 1, readCsMetric("scope.cluster"));
    }

    // mongos
    {
        // Collection scope.
        getExpCtx()->setNamespaceString(collectionNss);
        const long long beforeColl = readCsMetric("scope.collection");
        openOnMongos(BSON("$changeStream" << BSONObj()));
        ASSERT_EQ(beforeColl + 1, readCsMetric("scope.collection"));

        // Database scope.
        getExpCtx()->setNamespaceString(databaseNss);
        const long long beforeDb = readCsMetric("scope.db");
        openOnMongos(BSON("$changeStream" << BSONObj()));
        ASSERT_EQ(beforeDb + 1, readCsMetric("scope.db"));

        // Cluster scope: admin db with allChangesForCluster=true.
        getExpCtx()->setNamespaceString(adminNss);
        const long long beforeCluster = readCsMetric("scope.cluster");
        openOnMongos(BSON("$changeStream" << BSON("allChangesForCluster" << true)));
        ASSERT_EQ(beforeCluster + 1, readCsMetric("scope.cluster"));
    }
}

// Verify that option and scope counters are visible through the otel pipeline, not just
// serverStatus. The counters are eagerly initialized at static-init time so they exist before any
// stream is opened.
TEST_F(ChangeStreamMetricsTest, OptionAndScopeMetricsAreVisibleViaOtel) {
    otel::metrics::OtelMetricsCapturer capturer;
    if (!capturer.canReadMetrics()) {
        return;
    }

    // mongod
    {
        const auto beforeOption = capturer.readInt64Counter(
            otel::metrics::MetricNames::kChangeStreamOptionShowExpandedEvents);
        const auto beforeScope =
            capturer.readInt64Counter(otel::metrics::MetricNames::kChangeStreamScopeCollection);

        openOnMongod(BSON("$changeStream" << BSON("showExpandedEvents" << true)));

        ASSERT_EQ(capturer.readInt64Counter(
                      otel::metrics::MetricNames::kChangeStreamOptionShowExpandedEvents),
                  beforeOption + 1);
        ASSERT_EQ(
            capturer.readInt64Counter(otel::metrics::MetricNames::kChangeStreamScopeCollection),
            beforeScope + 1);
    }

    // mongos
    {
        const auto beforeOption = capturer.readInt64Counter(
            otel::metrics::MetricNames::kChangeStreamOptionShowExpandedEvents);
        const auto beforeScope =
            capturer.readInt64Counter(otel::metrics::MetricNames::kChangeStreamScopeCollection);

        openOnMongos(BSON("$changeStream" << BSON("showExpandedEvents" << true)));

        ASSERT_EQ(capturer.readInt64Counter(
                      otel::metrics::MetricNames::kChangeStreamOptionShowExpandedEvents),
                  beforeOption + 1);
        ASSERT_EQ(
            capturer.readInt64Counter(otel::metrics::MetricNames::kChangeStreamScopeCollection),
            beforeScope + 1);
    }
}

TEST_F(ChangeStreamMetricsTest, EndOfTransactionMetricsRenderPerRole) {
    // The allowEndOfTransaction gauge is the only both-role EOT metric and lives in the None tree;
    // the event counters are role-scoped (transformed: ShardServer, emitted: RouterServer).
    unittest::ServerParameterGuard eotParam("allowEndOfTransaction", true);
    {
        BSONObjBuilder bob;
        globalMetricTreeSet()[ClusterRole::None].appendTo(bob);
        BSONObj root = bob.obj();
        auto changeStreams = root["metrics"].embeddedObject()["changeStreams"].embeddedObject();
        ASSERT(changeStreams["event"].eoo());
        ASSERT(!changeStreams["endOfTransaction"].eoo());
        ASSERT_EQ(changeStreams["endOfTransaction"]
                      .embeddedObject()["allowEndOfTransaction"]
                      .numberLong(),
                  1);
    }
    // Router-only metrics live in the RouterServer tree only.
    {
        BSONObjBuilder bob;
        globalMetricTreeSet()[ClusterRole::RouterServer].appendTo(bob);
        BSONObj root = bob.obj();
        auto changeStreams = root["metrics"].embeddedObject()["changeStreams"].embeddedObject();
        auto eot = changeStreams["endOfTransaction"].embeddedObject();
        // All of these counters and gauges are process-global, and other tests in this binary
        // drive end-of-transaction synthesis and refused lookbacks, so only their presence is
        // asserted here.
        ASSERT(!eot["rebuilds"].embeddedObject()["succeeded"].eoo());
        ASSERT(!eot["rebuilds"].embeddedObject()["failed"].eoo());
        ASSERT(!eot["rebuildTimeMicros"].eoo());
        ASSERT(!eot["synthesis"].embeddedObject()["pbrtBumps"].eoo());
        auto txn = eot["synthesis"].embeddedObject()["transactions"].embeddedObject();
        ASSERT(!txn["tracked"].eoo());
        ASSERT(!txn["evictedEntries"].eoo());
        ASSERT(!eot["completedWithRemovedShards"].eoo());
        ASSERT(!eot["lookbackDistanceExceeded"].eoo());
        // The emitted-event counter is process-global and other tests in this binary drive
        // end-of-transaction synthesis, so only its presence is asserted here.
        ASSERT(!changeStreams["event"]
                    .embeddedObject()["endOfTransaction"]
                    .embeddedObject()["emitted"]
                    .eoo());
    }
    // mongod-only metrics live in the ShardServer tree only.
    {
        BSONObjBuilder bob;
        globalMetricTreeSet()[ClusterRole::ShardServer].appendTo(bob);
        BSONObj root = bob.obj();
        auto changeStreams = root["metrics"].embeddedObject()["changeStreams"].embeddedObject();
        auto eot = changeStreams["endOfTransaction"].embeddedObject();
        ASSERT(!eot["requiredMissingMetadata"].eoo());
        // The requiredMissingMetadata counter is process-global and other tests in this binary
        // fail required streams on ineligible transactions, so only its presence is asserted.
        auto eventEot =
            changeStreams["event"].embeddedObject()["endOfTransaction"].embeddedObject();
        ASSERT(!eventEot["transformed"].eoo());
        ASSERT(!eventEot["control"].eoo());
    }
}

TEST_F(ChangeStreamMetricsTest, EndOfTransactionRouterMetricsAbsentFromMongodTrees) {
    for (auto role : {ClusterRole::None, ClusterRole::ShardServer}) {
        BSONObjBuilder bob;
        globalMetricTreeSet()[role].appendTo(bob);
        BSONObj root = bob.obj();
        auto changeStreams = root["metrics"].embeddedObject()["changeStreams"].embeddedObject();
        auto eot = changeStreams["endOfTransaction"].embeddedObject();
        ASSERT(eot["rebuilds"].eoo());
        ASSERT(eot["synthesis"].eoo());
        ASSERT(eot["completedWithRemovedShards"].eoo());
        ASSERT(eot["lookbackDistanceExceeded"].eoo());
        // Neither event counter is both-role: the None tree carries no 'event' subtree at all; a
        // shard-server tree carries only the transformed counter (asserted in RenderPerRole).
        if (role == ClusterRole::None) {
            ASSERT(changeStreams["event"].eoo());
        } else {
            auto eventEot =
                changeStreams["event"].embeddedObject()["endOfTransaction"].embeddedObject();
            ASSERT(!eventEot["transformed"].eoo());
            ASSERT(eventEot["emitted"].eoo());
        }
    }
}

TEST_F(ChangeStreamMetricsTest, EndOfTransactionMongodMetricAbsentFromRouterTree) {
    BSONObjBuilder bob;
    globalMetricTreeSet()[ClusterRole::RouterServer].appendTo(bob);
    BSONObj root = bob.obj();
    auto changeStreams = root["metrics"].embeddedObject()["changeStreams"].embeddedObject();
    ASSERT(changeStreams["endOfTransaction"].embeddedObject()["requiredMissingMetadata"].eoo());
    auto eventEot = changeStreams["event"].embeddedObject()["endOfTransaction"].embeddedObject();
    ASSERT(eventEot["transformed"].eoo());
    ASSERT(eventEot["control"].eoo());
}

TEST_F(ChangeStreamMetricsTest, RecordChangeEventEmittedDispatchesEndOfTransaction) {
    const long long before =
        readCsMetric(ClusterRole::ShardServer, "event.endOfTransaction.transformed");
    change_stream::recordChangeEventTransformed("endOfTransaction"sv);
    ASSERT_EQ(before + 1,
              readCsMetric(ClusterRole::ShardServer, "event.endOfTransaction.transformed"));

    // Unknown operation types are ignored; later work adds the regular event types.
    change_stream::recordChangeEventTransformed("insert"sv);
    change_stream::recordChangeEventTransformed(""sv);
    ASSERT_EQ(before + 1,
              readCsMetric(ClusterRole::ShardServer, "event.endOfTransaction.transformed"));
}

TEST_F(ChangeStreamMetricsTest, SynthesizedEndOfTransactionEventsAreCounted) {
    // The synthesized endOfTransaction event is produced by the
    // 'featureFlagEndOfTransactionChangeEventSynthesis' path, which requires the server parameter,
    // the 'showEndOfTransaction' opt-in and the marker on the committing applyOps.
    unittest::ServerParameterGuard eotFlag("featureFlagEndOfTransactionChangeEventSynthesis", true);
    unittest::ServerParameterGuard eotParam("allowEndOfTransaction", true);

    const auto spec =
        BSON(DSChangeStream::kStageName << BSON("showEndOfTransaction" << "whenAvailable"));

    Document applyOpsDoc{
        {"applyOps",
         Value{std::vector<Document>{
             Document{{"op", "i"sv},
                      {"ns", nss.ns_forTest()},
                      {"ui", testUuid()},
                      {"o", Value{Document{{"_id", 1}, {"x", "a"sv}}}}},
         }}},
        {"allowEndOfTransaction", true},
    };

    const long long before =
        readCsMetric(ClusterRole::ShardServer, "event.endOfTransaction.transformed");
    std::vector<Document> results = getApplyOpsResults(applyOpsDoc, testLsid(), spec);

    // The transaction has one event plus the synthesized endOfTransaction event.
    ASSERT_EQ(results.size(), 2UL);
    ASSERT_EQ(results[1][DSChangeStream::kOperationTypeField].getString(),
              DSChangeStream::kEndOfTransactionOpType);
    ASSERT_EQ(before + 1,
              readCsMetric(ClusterRole::ShardServer, "event.endOfTransaction.transformed"));
}

TEST_F(ChangeStreamMetricsTest, UnwatchedNamespaceSynthesizedEndOfTransactionEventsAreNotCounted) {
    // The synthesized endOfTransaction event is produced by the
    // 'featureFlagEndOfTransactionChangeEventSynthesis' path, which requires the server parameter,
    // the 'showEndOfTransaction' opt-in and the marker on the committing applyOps.
    unittest::ServerParameterGuard eotFlag("featureFlagEndOfTransactionChangeEventSynthesis", true);
    unittest::ServerParameterGuard eotParam("allowEndOfTransaction", true);

    const auto spec =
        BSON(DSChangeStream::kStageName << BSON("showEndOfTransaction" << "whenAvailable"));

    OperationSessionInfo sessionInfo;
    sessionInfo.setTxnNumber(1);
    sessionInfo.setSessionId(makeLogicalSessionIdForTest());

    // Create two applyOps entries that together represent a whole transaction touching only a
    // namespace this change stream does not watch.
    repl::OpTime applyOpsOpTime1(Timestamp(100, 1), 1);
    Document applyOps1{
        {"applyOps",
         V{std::vector<Document>{
             D{{"op", "i"sv},
               {"ns", "someotherdb.collname"sv},
               {"ui", testUuid()},
               {"o", V{D{{"_id", 1}}}},
               {"o2", V{D{{"_id", 1}}}}},
         }}},
        {"partialTxn", true},
    };

    auto transactionEntry1 = makeOplogEntry(OpTypeEnum::kCommand,
                                            nss.getCommandNS(),
                                            applyOps1.toBson(),
                                            testUuid(),
                                            boost::none,  // fromMigrate
                                            boost::none,  // o2 field
                                            applyOpsOpTime1,
                                            sessionInfo,
                                            repl::OpTime());

    repl::OpTime applyOpsOpTime2(Timestamp(100, 2), 1);
    Document applyOps2{
        {"applyOps",
         V{std::vector<Document>{
             D{{"op", "i"sv},
               {"ns", "someotherdb.collname"sv},
               {"ui", testUuid()},
               {"o", V{D{{"_id", 2}}}},
               {"o2", V{D{{"_id", 2}}}}},
         }}},
        /* The absence of the "partialTxn" and "prepare" fields indicates that this command commits
           the transaction. */
        {"allowEndOfTransaction", true},
    };

    // The committing entry links to the first applyOps entry via
    // 'prevWriteOpTimeInTransaction', so the iterator walks the multi-entry chain arm where the
    // synthesized endOfTransaction event can be dropped for not touching the watched namespace.
    auto transactionEntry2 = makeOplogEntry(OpTypeEnum::kCommand,
                                            nss.getCommandNS(),
                                            applyOps2.toBson(),
                                            testUuid(),
                                            boost::none,  // fromMigrate
                                            boost::none,  // o2 field
                                            applyOpsOpTime2,
                                            sessionInfo,
                                            applyOpsOpTime1);

    const long long before =
        readCsMetric(ClusterRole::ShardServer, "event.endOfTransaction.transformed");

    auto execPipeline = makeExecPipeline(transactionEntry2, spec);
    auto transform = execPipeline->getStages()[3].get();
    invariant(dynamic_cast<exec::agg::ChangeStreamTransformStage*>(transform) != nullptr);

    // Populate the MockTransactionHistoryEditor in reverse chronological order.
    getExpCtx()->setMongoProcessInterface(std::make_unique<ChangeStreamMockMongoInterface>(
        std::vector<repl::OplogEntry>{transactionEntry2, transactionEntry1}));

    std::vector<Document> results;
    auto next = transform->getNext();
    while (next.isAdvanced()) {
        results.push_back(next.releaseDocument());
        next = transform->getNext();
    }

    // The transaction touched only an unwatched namespace, so no endOfTransaction event is
    // synthesized downstream and the event counter must not move.
    ASSERT_EQ(results.size(), 0u);
    ASSERT_EQ(before, readCsMetric(ClusterRole::ShardServer, "event.endOfTransaction.transformed"));
}

TEST_F(ChangeStreamMetricsTest, CoordinatedCommitAccountingControlEventsAreCounted) {
    // A coordinated (multi-shard) transaction's commit entry is turned into an accounting control
    // event by the shard's unwind stage, for the router to synthesize the user-visible event from.
    // The control event bypasses the transform stage, so only the control counter advances.
    unittest::ServerParameterGuard eotFlag("featureFlagEndOfTransactionChangeEventSynthesis", true);
    unittest::ServerParameterGuard eotParam("allowEndOfTransaction", true);
    unittest::ServerParameterGuard v2Flag("featureFlagChangeStreamReaderV2", true);
    unittest::ServerParameterGuard preciseShardTargeting(
        "featureFlagChangeStreamPreciseShardTargeting", true);
    ScopedChangeStreamReaderBuilderMock readerBuilder(
        std::make_unique<ChangeStreamReaderBuilderMock>());
    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;

    getExpCtx()->setFromRouter(true);

    const auto spec =
        BSON(DSChangeStream::kStageName << BSON("showEndOfTransaction" << "whenAvailable"));

    repl::OpTime applyOpsOpTime(Timestamp(99, 1), 1);
    auto preparedTransaction = makePreparedApplyOpsEntry(nss, applyOpsOpTime);
    const BSONObj scopes =
        BSON("shardId" << "shardA"
                       << "collectionParticipants" << BSON(nss.ns_forTest() << BSON_ARRAY(0 << 1))
                       << "clusterParticipants" << BSON_ARRAY("shardA" << "shardB"));
    auto commitEntry = makeCoordinatedCommitEntry(scopes, applyOpsOpTime);

    const long long controlBefore =
        readCsMetric(ClusterRole::ShardServer, "event.endOfTransaction.control");
    const long long transformedBefore =
        readCsMetric(ClusterRole::ShardServer, "event.endOfTransaction.transformed");

    std::vector<GetNextResult> results =
        runShardPipeline(this, commitEntry, {preparedTransaction}, spec);

    // The transaction's insert passes through as a regular event, followed by the accounting
    // control event.
    ASSERT_EQ(results.size(), 2u);
    ASSERT_TRUE(results[1].isAdvancedControlDocument());
    ASSERT_EQ(results[1].getDocument()[DSChangeStream::kOperationTypeField].getString(),
              DSChangeStream::kEndOfTransactionOpType);

    ASSERT_EQ(controlBefore + 1,
              readCsMetric(ClusterRole::ShardServer, "event.endOfTransaction.control"));
    // The control event bypasses the transform stage, so the transformed counter does not move.
    ASSERT_EQ(transformedBefore,
              readCsMetric(ClusterRole::ShardServer, "event.endOfTransaction.transformed"));
}

TEST_F(ChangeStreamStageTest, ChangeStreamDependencyTrackingTests) {
    auto makeSpec = [] {
        DocumentSourceChangeStreamSpec spec;
        spec.setStartAtOperationTime(kDefaultTs);
        spec.setFullDocument(FullDocumentModeEnum::kUpdateLookup);
        return spec;
    };
    auto containsField = [](const DepsTracker& deps, std::string_view field) {
        return deps.fields.contains(std::string{field});
    };

    {
        auto stage = DocumentSourceChangeStreamCheckInvalidate::create(getExpCtx(), makeSpec());
        DepsTracker deps(DepsTracker::kAllMetadata);
        ASSERT_EQ(DepsTracker::State::SEE_NEXT, stage->getDependencies(&deps));
        ASSERT_TRUE(containsField(deps, DSChangeStream::kOperationTypeField));
        ASSERT_TRUE(containsField(deps, DSChangeStream::kClusterTimeField));
        ASSERT_TRUE(containsField(deps, DSChangeStream::kWallTimeField));
        ASSERT_TRUE(deps.getNeedsMetadata(DocumentMetadataFields::MetaType::kSortKey));
        ASSERT_FALSE(deps.needWholeDocument);
    }

    {
        auto stage = DocumentSourceChangeStreamAddPostImage::create(getExpCtx(), makeSpec());
        DepsTracker deps(DepsTracker::kAllMetadata);
        ASSERT_EQ(DepsTracker::State::SEE_NEXT, stage->getDependencies(&deps));
        ASSERT_FALSE(containsField(deps, DSChangeStream::kTxnNumberField));
    }

    {
        auto spec = makeSpec();
        spec.setFullDocument(FullDocumentModeEnum::kRequired);
        auto stage = DocumentSourceChangeStreamAddPostImage::create(getExpCtx(), spec);
        DepsTracker deps(DepsTracker::kAllMetadata);
        ASSERT_EQ(DepsTracker::State::SEE_NEXT, stage->getDependencies(&deps));
        ASSERT_TRUE(containsField(deps, DSChangeStream::kClusterTimeField));
        ASSERT_TRUE(containsField(deps, DSChangeStream::kTxnNumberField));
    }

    {
        auto stage = DocumentSourceChangeStreamSplitLargeEvent::create(getExpCtx(), makeSpec());
        DepsTracker deps(DepsTracker::kAllMetadata);
        ASSERT_EQ(DepsTracker::State::SEE_NEXT, stage->getDependencies(&deps));
        ASSERT_TRUE(deps.needWholeDocument);
        ASSERT_TRUE(deps.getNeedsMetadata(DocumentMetadataFields::MetaType::kSortKey));
    }

    {
        auto stage = DocumentSourceChangeStreamInjectControlEvents::create(
            getExpCtx(),
            BSON("movePrimary" << "transformToControlEvent"
                               << "moveChunk" << "transformToControlEvent"
                               << "namespacePlacementChanged" << "transformToControlEvent"));
        DepsTracker deps(DepsTracker::kAllMetadata);
        ASSERT_EQ(DepsTracker::State::SEE_NEXT, stage->getDependencies(&deps));
        ASSERT_TRUE(containsField(deps, DSChangeStream::kOperationTypeField));
        ASSERT_TRUE(containsField(deps, DSChangeStream::kClusterTimeField));
        ASSERT_TRUE(containsField(deps, DSChangeStream::kOperationDescriptionField));
        ASSERT_TRUE(containsField(deps, DSChangeStream::kNamespaceField));
        ASSERT_FALSE(containsField(deps, DSChangeStream::kFullDocumentField));
        ASSERT_FALSE(deps.needWholeDocument);
    }

    {
        auto stage = DocumentSourceChangeStreamInjectControlEvents::create(
            getExpCtx(), BSON("someUnknownEvent" << "transformToControlEvent"));
        DepsTracker deps(DepsTracker::kAllMetadata);
        ASSERT_EQ(DepsTracker::State::SEE_NEXT, stage->getDependencies(&deps));
        ASSERT_TRUE(deps.needWholeDocument);
    }

    {
        auto stage = DocumentSourceChangeStreamEndOfTransaction::create(getExpCtx());
        DepsTracker deps(DepsTracker::kAllMetadata);
        ASSERT_EQ(DepsTracker::State::SEE_NEXT, stage->getDependencies(&deps));
        ASSERT_TRUE(containsField(deps, DSChangeStream::kOperationTypeField));
        ASSERT_TRUE(containsField(deps, DSChangeStream::kClusterTimeField));
        ASSERT_TRUE(containsField(deps, DSChangeStream::kWallTimeField));
        ASSERT_TRUE(containsField(deps, DSChangeStream::kLsidField));
        ASSERT_TRUE(containsField(deps, DSChangeStream::kTxnNumberField));
        ASSERT_TRUE(containsField(deps, DSChangeStream::kCommitTimestampField));
        ASSERT_TRUE(containsField(deps, DSChangeStream::kEndOfTransactionScopesField));
        ASSERT_TRUE(
            deps.getNeedsMetadata(DocumentMetadataFields::MetaType::kChangeStreamControlEvent));
        ASSERT_TRUE(deps.getNeedsMetadata(DocumentMetadataFields::MetaType::kSortKey));
    }

    {
        auto stage = DocumentSourceChangeStreamUnwindTransaction::create(getExpCtx());
        DepsTracker deps(DepsTracker::kAllMetadata);
        ASSERT_EQ(DepsTracker::State::SEE_NEXT, stage->getDependencies(&deps));
        ASSERT_TRUE(containsField(deps, repl::OplogEntry::kObject2FieldName));
    }

    {
        auto spec = makeSpec();
        spec.setShowErrorsAsEvents(true);
        getExpCtx()->setChangeStreamSpec(spec);
        auto stage = DocumentSourceChangeStreamHandleTopologyChange::create(getExpCtx());
        DepsTracker deps(DepsTracker::kAllMetadata);
        ASSERT_EQ(DepsTracker::State::SEE_NEXT, stage->getDependencies(&deps));
        ASSERT_TRUE(deps.getNeedsMetadata(
            DocumentMetadataFields::MetaType::kChangeStreamResumeGapTimestamp));
    }

    {
        auto spec = makeSpec();
        spec.setShowErrorsAsEvents(true);
        getExpCtx()->setChangeStreamSpec(spec);
        auto stage = DocumentSourceChangeStreamHandleTopologyChangeV2::create(getExpCtx());
        DepsTracker deps(DepsTracker::kAllMetadata);
        ASSERT_EQ(DepsTracker::State::SEE_NEXT, stage->getDependencies(&deps));
        ASSERT_TRUE(
            deps.getNeedsMetadata(DocumentMetadataFields::MetaType::kChangeStreamControlEvent));
        ASSERT_TRUE(deps.getNeedsMetadata(
            DocumentMetadataFields::MetaType::kChangeStreamResumeGapTimestamp));
        ASSERT_TRUE(deps.getNeedsMetadata(DocumentMetadataFields::MetaType::kSortKey));
    }

    {
        getExpCtx()->setChangeStreamSpec(makeSpec());
        auto stage = DocumentSourceChangeStreamHandleTopologyChange::create(getExpCtx());
        DepsTracker deps(DepsTracker::kAllMetadata);
        ASSERT_EQ(DepsTracker::State::SEE_NEXT, stage->getDependencies(&deps));
        ASSERT_FALSE(deps.getNeedsMetadata(
            DocumentMetadataFields::MetaType::kChangeStreamResumeGapTimestamp));
    }

    {
        getExpCtx()->setChangeStreamSpec(makeSpec());
        auto stage = DocumentSourceChangeStreamHandleTopologyChangeV2::create(getExpCtx());
        DepsTracker deps(DepsTracker::kAllMetadata);
        ASSERT_EQ(DepsTracker::State::SEE_NEXT, stage->getDependencies(&deps));
        ASSERT_FALSE(deps.getNeedsMetadata(
            DocumentMetadataFields::MetaType::kChangeStreamResumeGapTimestamp));
    }

    {
        auto spec = makeSpec();
        spec.setFullDocumentBeforeChange(FullDocumentBeforeChangeModeEnum::kRequired);
        auto stage = DocumentSourceChangeStreamAddPreImage::create(getExpCtx(), spec);
        DepsTracker deps(DepsTracker::kAllMetadata);
        ASSERT_EQ(DepsTracker::State::SEE_NEXT, stage->getDependencies(&deps));
        ASSERT_TRUE(deps.getNeedsMetadata(DocumentMetadataFields::MetaType::kSortKey));
    }

    {
        auto spec = makeSpec();
        getExpCtx()->setChangeStreamSpec(spec);
        auto stage = DocumentSourceChangeStreamCheckResumability::create(getExpCtx(), spec);
        DepsTracker deps(DepsTracker::kAllMetadata);
        ASSERT_EQ(DepsTracker::State::SEE_NEXT, stage->getDependencies(&deps));
        ASSERT_TRUE(containsField(deps, DSChangeStream::kOperationTypeField));
        ASSERT_TRUE(containsField(deps, DSChangeStream::kIdField));
        ASSERT_TRUE(containsField(deps, DSChangeStream::kClusterTimeField));
        ASSERT_TRUE(containsField(deps, DSChangeStream::kWallTimeField));
        ASSERT_TRUE(containsField(deps, DSChangeStream::kNamespaceField));
        ASSERT_TRUE(containsField(deps, DSChangeStream::kDocumentKeyField));
        ASSERT_FALSE(containsField(deps, "error.source"));
    }

    {
        auto spec = makeSpec();
        spec.setShowErrorsAsEvents(true);
        getExpCtx()->setChangeStreamSpec(spec);
        auto stage = DocumentSourceChangeStreamCheckResumability::create(getExpCtx(), spec);
        DepsTracker deps(DepsTracker::kAllMetadata);
        ASSERT_EQ(DepsTracker::State::SEE_NEXT, stage->getDependencies(&deps));
        ASSERT_TRUE(containsField(deps, "error.source"));
    }

    {
        auto stage = DocumentSourceChangeStreamConvertErrors::create(getExpCtx());
        DepsTracker deps(DepsTracker::kAllMetadata);
        ASSERT_EQ(DepsTracker::State::SEE_NEXT, stage->getDependencies(&deps));
        ASSERT_TRUE(deps.needWholeDocument);
        ASSERT_TRUE(containsField(deps, DSChangeStream::kOperationTypeField));
        ASSERT_TRUE(containsField(deps, "error.source"));
    }
}

}  // namespace

}  // namespace mongo
