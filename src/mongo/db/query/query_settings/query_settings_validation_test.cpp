// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/bson/bsonobj.h"
#include "mongo/bson/json.h"
#include "mongo/db/pipeline/expression_context_for_test.h"
#include "mongo/db/query/query_fcv_environment_for_test.h"
#include "mongo/db/query/query_settings/query_settings_service.h"
#include "mongo/db/repl/replication_coordinator_mock.h"
#include "mongo/db/service_context_test_fixture.h"
#include "mongo/db/topology/sharding_state.h"
#include "mongo/unittest/ensure_fcv.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/serialization_context.h"
#include "mongo/util/version/releases.h"

#include <string_view>

namespace mongo::query_settings {
namespace {
using namespace std::literals::string_view_literals;

class QuerySettingsValidationTestFixture : public ServiceContextTest {
protected:
    QuerySettingsValidationTestFixture() {
        ShardingState::create(getServiceContext());
        expCtx = make_intrusive<ExpressionContextForTest>();
        query_settings::QuerySettingsService::initializeForTest(getServiceContext());
        // A $changeStream representative query is only legal on a replica set (or mongos), so a
        // replication coordinator must be present to build one.
        repl::ReplicationCoordinator::set(
            getServiceContext(),
            std::make_unique<repl::ReplicationCoordinatorMock>(getServiceContext()));
    }

    QuerySettingsService& service() {
        return QuerySettingsService::get(getServiceContext());
    }

    boost::intrusive_ptr<ExpressionContext> expCtx;
};

/*
 * Checks that query settings commands fail the validation with the 'errorCode' code.
 */
void assertInvalidQueryWithAnyQuerySettings(OperationContext* opCtx,
                                            const BSONObj& representativeQuery,
                                            size_t errorCode) {
    auto representativeQueryInfo =
        createRepresentativeInfo(opCtx, representativeQuery, boost::none);
    ASSERT_THROWS_CODE(QuerySettingsService::get(opCtx).validateQueryCompatibleWithAnyQuerySettings(
                           representativeQueryInfo),
                       DBException,
                       errorCode);
}

void assertInvalidQueryAndQuerySettingsCombination(OperationContext* opCtx,
                                                   const BSONObj& representativeQuery,
                                                   const QuerySettings& querySettings,
                                                   size_t errorCode) {
    auto representativeQueryInfo =
        createRepresentativeInfo(opCtx, representativeQuery, boost::none);
    ASSERT_THROWS_CODE(QuerySettingsService::get(opCtx).validateQueryCompatibleWithQuerySettings(
                           representativeQueryInfo, querySettings),
                       DBException,
                       errorCode);
}

NamespaceSpec makeNamespace(std::string_view dbName, std::string_view collName) {
    NamespaceSpec ns;
    ns.setDb(
        DatabaseNameUtil::deserialize(boost::none, dbName, SerializationContext::stateDefault()));
    ns.setColl(collName);
    return ns;
}

TEST_F(QuerySettingsValidationTestFixture, QuerySettingsCannotBeAppliedOnIdHack) {
    const BSONObj representativeQ =
        fromjson("{find: 'someColl', filter: {_id: 123}, $db: 'testDb'}");
    QuerySettings querySettings;
    assertInvalidQueryWithAnyQuerySettings(expCtx->getOperationContext(), representativeQ, 7746606);
}

TEST_F(QuerySettingsValidationTestFixture, QuerySettingsCannotBeAppliedWithEncryptionInfo) {
    const BSONObj representativeQ = fromjson(R"(
        {
            aggregate: "order",
            $db: "testDB",
            pipeline: [{
                $lookup: {
                from: "inventory",
                localField: "item",
                foreignField: "sku",
                as: "inventory_docs"
                }
            }],
            encryptionInformation: {
                schema: {}
            }
        }
    )");
    assertInvalidQueryWithAnyQuerySettings(expCtx->getOperationContext(), representativeQ, 7746600);
}

TEST_F(QuerySettingsValidationTestFixture, QuerySettingsCannotBeAppliedOnEncryptedColl) {
    const BSONObj representativeQ = fromjson(R"(
        {find: "enxcol_.basic.esc", $db: "testDB"}
    )");
    assertInvalidQueryWithAnyQuerySettings(expCtx->getOperationContext(), representativeQ, 7746601);
}

TEST_F(QuerySettingsValidationTestFixture, QuerySettingsCanBeAppliedOnWholeClusterChangeStream) {
    // A whole-cluster change stream runs on the internal 'admin' database
    // (admin.$cmd.aggregate) but is a legitimate, user-facing query shape, so it is allowed.
    const BSONObj representativeQ = fromjson(R"(
        {
            aggregate: 1,
            $db: "admin",
            pipeline: [{$changeStream: {allChangesForCluster: true}}],
            cursor: {}
        }
    )");
    auto representativeQueryInfo =
        createRepresentativeInfo(expCtx->getOperationContext(), representativeQ, boost::none);
    ASSERT_TRUE(representativeQueryInfo.isAllChangesForClusterChangeStream);
    ASSERT_DOES_NOT_THROW(
        service().validateQueryCompatibleWithAnyQuerySettings(representativeQueryInfo));
}

TEST_F(QuerySettingsValidationTestFixture, QuerySettingsCannotBeAppliedOnOtherInternalDbQueries) {
    // A query on an internal database that is not a whole-cluster change stream is still rejected.
    const BSONObj representativeQ = fromjson("{find: 'someColl', $db: 'admin'}");
    assertInvalidQueryWithAnyQuerySettings(expCtx->getOperationContext(), representativeQ, 8584900);
}

TEST_F(QuerySettingsValidationTestFixture,
       QuerySettingsCannotBeAppliedOnAllChangesForClusterOnNonCollectionlessNamespace) {
    // Setting 'allChangesForCluster' on a namespace that is not the collectionless 'admin'
    // aggregate must not bypass the internal-database restriction.
    const BSONObj representativeQ = fromjson(R"(
        {
            aggregate: "someColl",
            $db: "admin",
            pipeline: [{$changeStream: {allChangesForCluster: true}}],
            cursor: {}
        }
    )");
    assertInvalidQueryWithAnyQuerySettings(expCtx->getOperationContext(), representativeQ, 8584900);
}

TEST_F(QuerySettingsValidationTestFixture,
       QuerySettingsCannotBeAppliedOnAllChangesForClusterOnConfigDb) {
    // A whole-cluster change stream may only run on the 'admin' database, so setting the flag on
    // the 'config' database must not bypass the internal-database restriction.
    const BSONObj representativeQ = fromjson(R"(
        {
            aggregate: 1,
            $db: "config",
            pipeline: [{$changeStream: {allChangesForCluster: true}}],
            cursor: {}
        }
    )");
    assertInvalidQueryWithAnyQuerySettings(expCtx->getOperationContext(), representativeQ, 8584900);
}

TEST_F(QuerySettingsValidationTestFixture,
       QuerySettingsCannotBeAppliedOnAllChangesForClusterOnSystemCollection) {
    // Setting 'allChangesForCluster' on a system collection must not bypass the system-collection
    // restriction.
    const BSONObj representativeQ = fromjson(R"(
        {
            aggregate: "system.views",
            $db: "testDB",
            pipeline: [{$changeStream: {allChangesForCluster: true}}],
            cursor: {}
        }
    )");
    assertInvalidQueryWithAnyQuerySettings(expCtx->getOperationContext(), representativeQ, 8584901);
}

TEST_F(QuerySettingsValidationTestFixture, QuerySettingsCannotBeAppliedOnSystemCollections) {
    const BSONObj representativeQ = fromjson("{find: 'system.views', $db: 'testDB'}");
    assertInvalidQueryWithAnyQuerySettings(expCtx->getOperationContext(), representativeQ, 8584901);
}

TEST_F(QuerySettingsValidationTestFixture,
       QuerySettingsWithRejectCannotBeSetOnQueriesWithSystemStageAsFirstStage) {
    QuerySettings rejectionSettings;
    rejectionSettings.setReject(true);

    auto collectionlessNss = NamespaceString::makeCollectionlessAggregateNSS(DatabaseName::kAdmin);
    const stdx::unordered_set<std::string_view, StringMapHasher>
        collectionLessRejectionIncompatibleStages = {
            "$querySettings"sv,
            "$listSessions"sv,
            "$listSampledQueries"sv,
            "$queryStats"sv,
            "$currentOp"sv,
            "$listCatalog"sv,
            "$listLocalSessions"sv,
        };

    for (auto&& stage : QuerySettingsService::getRejectionIncompatibleStages()) {
        // Avoid testing these stages, as they require more complex setup.
        if (stage == "$listLocalSessions" || stage == "$listSessions" ||
            stage == "$listSampledQueries") {
            continue;
        }

        auto aggCmdBSON = [&]() {
            if (collectionLessRejectionIncompatibleStages.contains(stage)) {
                return BSON("aggregate" << collectionlessNss.coll() << "$db"
                                        << collectionlessNss.db_forTest() << "pipeline"
                                        << BSON_ARRAY(BSON(stage << BSONObj())));
            }

            return BSON("aggregate" << "testColl"
                                    << "$db"
                                    << "testColl"
                                    << "pipeline" << BSON_ARRAY(BSON(stage << BSONObj())));
        }();

        assertInvalidQueryAndQuerySettingsCombination(
            expCtx->getOperationContext(), aggCmdBSON, rejectionSettings, 8705200);
    }
}

TEST_F(QuerySettingsValidationTestFixture, QuerySettingsCannotUseUuidAsNs) {
    auto s1 = "00000000-0000-4000-8000-000000000000";
    auto uuid1Res = UUID::parse(s1);
    ASSERT_OK(uuid1Res);
    ASSERT(UUID::isUUIDString(s1));
    const BSONObj representativeQ = BSON("find" << uuid1Res.getValue() << "$db"
                                                << "testDB"
                                                << "filter" << BSON("a" << BSONNULL));
    ASSERT_THROWS_CODE(
        createRepresentativeInfo(expCtx->getOperationContext(), representativeQ, boost::none),
        DBException,
        7746605);
}

TEST_F(QuerySettingsValidationTestFixture, QuerySettingsIndicesCannotReferToSameColl) {
    const BSONObj representativeQ = fromjson(R"(
        {find: "testColl", $db: "testDB"}
    )");
    auto ns = makeNamespace("testDB", "testColl");
    QuerySettings querySettings;
    auto indexSpecA = IndexHintSpec(ns, {IndexHint("sku")});
    auto indexSpecB = IndexHintSpec(ns, {IndexHint("uks")});
    querySettings.setIndexHints({{indexSpecA, indexSpecB}});
    service().simplifyQuerySettings(querySettings);
    ASSERT_THROWS_CODE(service().validateQuerySettings(querySettings), DBException, 7746608);
}

TEST_F(QuerySettingsValidationTestFixture, QuerySettingsCannotBeEmpty) {
    QuerySettings querySettings;
    service().simplifyQuerySettings(querySettings);
    ASSERT_THROWS_CODE(service().validateQuerySettings(querySettings), DBException, 7746604);
}

TEST_F(QuerySettingsValidationTestFixture, QuerySettingsCannotHaveDefaultValues) {
    QuerySettings querySettings;
    querySettings.setReject(false);
    service().simplifyQuerySettings(querySettings);
    ASSERT_THROWS_CODE(service().validateQuerySettings(querySettings), DBException, 7746604);
}

TEST_F(QuerySettingsValidationTestFixture, QuerySettingsMaxTimeMSZeroIsNormalizedToUnset) {
    QuerySettings querySettings;
    querySettings.setMaxTimeMS(0);
    service().simplifyQuerySettings(querySettings);
    ASSERT_EQUALS(querySettings.getMaxTimeMS(), boost::none);
}

TEST_F(QuerySettingsValidationTestFixture, QuerySettingsIndexHintsWithNoDbSpecified) {
    QuerySettings querySettings;
    NamespaceSpec ns;
    ns.setColl("collName"sv);
    querySettings.setIndexHints({{IndexHintSpec(ns, {IndexHint("a")})}});
    service().simplifyQuerySettings(querySettings);
    ASSERT_THROWS_CODE(service().validateQuerySettings(querySettings), DBException, 8727500);
}

TEST_F(QuerySettingsValidationTestFixture, QuerySettingsIndexHintsWithNoCollSpecified) {
    QuerySettings querySettings;
    NamespaceSpec ns;
    ns.setDb(DatabaseNameUtil::deserialize(
        boost::none /* tenantId */, "dbName"sv, SerializationContext::stateDefault()));
    querySettings.setIndexHints({{IndexHintSpec(ns, {IndexHint("a")})}});
    service().simplifyQuerySettings(querySettings);
    ASSERT_THROWS_CODE(service().validateQuerySettings(querySettings), DBException, 8727501);
}

TEST_F(QuerySettingsValidationTestFixture, QuerySettingsIndexHintsWithEmptyAllowedIndexes) {
    QuerySettings querySettings;
    auto ns = makeNamespace("testDB", "testColl");
    querySettings.setIndexHints({{IndexHintSpec(ns, {})}});
    service().simplifyQuerySettings(querySettings);
    ASSERT_EQUALS(querySettings.getIndexHints(), boost::none);
    ASSERT_THROWS_CODE(service().validateQuerySettings(querySettings), DBException, 7746604);
}

TEST_F(QuerySettingsValidationTestFixture, QuerySettingsIndexHintsWithAllEmptyAllowedIndexes) {
    QuerySettings querySettings;
    querySettings.setIndexHints({{
        IndexHintSpec(makeNamespace("testDB", "testColl1"), {}),
        IndexHintSpec(makeNamespace("testDB", "testColl2"), {}),
        IndexHintSpec(makeNamespace("testDB", "testColl3"), {}),
    }});
    service().simplifyQuerySettings(querySettings);
    ASSERT_EQUALS(querySettings.getIndexHints(), boost::none);
    ASSERT_THROWS_CODE(service().validateQuerySettings(querySettings), DBException, 7746604);
}

TEST_F(QuerySettingsValidationTestFixture, QuerySettingsIndexHintsWithSomeEmptyAllowedIndexes) {
    QuerySettings querySettings;
    querySettings.setIndexHints({{
        IndexHintSpec(makeNamespace("testDB", "testColl1"), {}),
        IndexHintSpec(makeNamespace("testDB", "testColl2"), {IndexHint("a")}),
    }});
    const auto expectedIndexHintSpec =
        IndexHintSpec(makeNamespace("testDB", "testColl2"), {IndexHint("a")});
    service().simplifyQuerySettings(querySettings);
    const auto simplifiedIndexHints = querySettings.getIndexHints();

    ASSERT_NE(simplifiedIndexHints, boost::none);
    const auto& indexHintsList = *simplifiedIndexHints;
    ASSERT_EQ(indexHintsList.size(), 1);
    const auto& actualIndexHintSpec = indexHintsList[0];
    ASSERT_BSONOBJ_EQ(expectedIndexHintSpec.toBSON(), actualIndexHintSpec.toBSON());
    ASSERT_DOES_NOT_THROW(service().validateQuerySettings(querySettings));
}

TEST_F(QuerySettingsValidationTestFixture, QuerySettingsIndexHintsWithEmptyKeyPattern) {
    QuerySettings querySettings;
    querySettings.setIndexHints({{
        IndexHintSpec(makeNamespace("testDB", "testColl"), {IndexHint(BSONObj{})}),
    }});
    service().simplifyQuerySettings(querySettings);
    ASSERT_THROWS_CODE(service().validateQuerySettings(querySettings), DBException, 9646000);
}

TEST_F(QuerySettingsValidationTestFixture, QuerySettingsIndexHintsWithInvalidKeyPattern) {
    QuerySettings querySettings;
    querySettings.setIndexHints({{
        IndexHintSpec(makeNamespace("testDB", "testColl"),
                      {IndexHint(BSON("a" << 1 << "b"
                                          << "some-string"))}),
    }});
    service().simplifyQuerySettings(querySettings);
    ASSERT_THROWS_CODE(service().validateQuerySettings(querySettings), DBException, 9646001);
}

TEST_F(QuerySettingsValidationTestFixture, QuerySettingsIndexHintsWithInvalidNaturalHint) {
    QuerySettings querySettings;
    querySettings.setIndexHints({{
        IndexHintSpec(makeNamespace("testDB", "testColl"),
                      {IndexHint(BSON("$natural" << 1 << "b" << 2))}),
    }});
    service().simplifyQuerySettings(querySettings);
    ASSERT_THROWS_CODE(service().validateQuerySettings(querySettings), DBException, 9646001);
}

TEST_F(QuerySettingsValidationTestFixture, QuerySettingsIndexHintsWithInvalidNaturalHintInverse) {
    QuerySettings querySettings;
    querySettings.setIndexHints({{
        IndexHintSpec(makeNamespace("testDB", "testColl"),
                      {IndexHint(BSON("b" << 2 << "$natural" << 1))}),
    }});
    service().simplifyQuerySettings(querySettings);
    ASSERT_THROWS_CODE(service().validateQuerySettings(querySettings), DBException, 9646001);
}

TEST_F(QuerySettingsValidationTestFixture,
       QueryShapeConfigurationsValidationFailsOnBSONObjectTooLarge) {
    QueryShapeConfigurationsWithTimestamp config;
    QuerySettings querySettings;
    std::string largeString(10 * 1024 * 1024, 'a');
    const BSONObj query = BSON("find" << "testColl" << "$db" << "testDB" << "filter"
                                      << BSON("$gt" << BSON(largeString << 1)));
    querySettings.setIndexHints({{
        IndexHintSpec(makeNamespace("testDB", "testColl"), {IndexHint(BSON(largeString << 1))}),
    }});
    QueryShapeConfiguration queryShapeConfiguration(query_shape::QueryShapeHash(), querySettings);
    queryShapeConfiguration.setRepresentativeQuery(query);
    config.queryShapeConfigurations = {queryShapeConfiguration};
    ASSERT_THROWS_CODE(service().validateQueryShapeConfigurations(config),
                       DBException,
                       ErrorCodes::BSONObjectTooLarge);
}

TEST_F(QuerySettingsValidationTestFixture, SimplifyQuerySettingsClearsEmptyKnobs) {
    QuerySettings settings;
    settings.setQueryKnobs(QuerySettingsKnobOverrides::fromBSON(BSONObj{}));
    ASSERT_TRUE(settings.getQueryKnobs().has_value());
    ASSERT_TRUE(settings.getQueryKnobs()->empty());
    service().simplifyQuerySettings(settings);
    ASSERT_FALSE(settings.getQueryKnobs().has_value());
}

TEST_F(QuerySettingsValidationTestFixture, SimplifyQuerySettingsStripsKnobDeletions) {
    QuerySettings settings;
    settings.setQueryKnobs(QuerySettingsKnobOverrides::fromBSON(
        BSON("testIntKnobWire" << 7 << "testBoolKnobWire" << BSONNULL)));
    service().simplifyQuerySettings(settings);
    // The removal sentinel is stripped; the real knob survives.
    ASSERT_TRUE(settings.getQueryKnobs().has_value());
    ASSERT_BSONOBJ_EQ(settings.getQueryKnobs()->toBSON(), BSON("testIntKnobWire" << 7));
}

TEST_F(QuerySettingsValidationTestFixture, SimplifyQuerySettingsClearsKnobsThatAreAllDeletions) {
    QuerySettings settings;
    settings.setQueryKnobs(
        QuerySettingsKnobOverrides::fromBSON(BSON("testIntKnobWire" << BSONNULL)));
    service().simplifyQuerySettings(settings);
    ASSERT_FALSE(settings.getQueryKnobs().has_value());
}

TEST_F(QuerySettingsValidationTestFixture, ValidateRejectsDuplicateKnobs) {
    QuerySettings settings;
    settings.setQueryKnobs(QuerySettingsKnobOverrides::fromBSON(
        BSON("testIntKnobWire" << 5 << "testIntKnobWire" << 10)));
    ASSERT_THROWS_CODE(service().validateQuerySettings(settings), DBException, 12366201);
}

// FCV validation of user-provided knob overrides. The feature flag's version is kLatest, so at
// any lower or transitional FCV the flag gate (12324800) rejects before the per-knob minFcv check
// (12955401) is reached; the per-knob check takes over once a knob's minFcv exceeds the flag's
// version in a future release. The rejection tests therefore assert rejection without pinning the
// error code.

TEST_F(QuerySettingsValidationTestFixture, ValidateQueryKnobsAcceptsSupportedKnobsOnLatestFcv) {
    QueryFCVEnvironmentForTest::setUp();
    // (Generic FCV reference): FCV-gated query knob validation test.
    unittest::EnsureFCV fcv(multiversion::GenericFCV::kLatest);
    unittest::ServerParameterGuard featureFlagGuard("featureFlagPqsQueryKnobs", true);

    QuerySettings settings;
    settings.setQueryKnobs(QuerySettingsKnobOverrides::fromBSON(
        BSON("testIntKnobWire" << 5 << "testLowFcvKnobWire" << 5)));
    service().validateQueryKnobs(expCtx->getOperationContext(), settings);
}

TEST_F(QuerySettingsValidationTestFixture, ValidateQueryKnobsRejectsKnobsWhenFlagDisabled) {
    QueryFCVEnvironmentForTest::setUp();
    // (Generic FCV reference): FCV-gated query knob validation test.
    unittest::EnsureFCV fcv(multiversion::GenericFCV::kLatest);
    unittest::ServerParameterGuard featureFlagGuard("featureFlagPqsQueryKnobs", false);

    QuerySettings settings;
    settings.setQueryKnobs(QuerySettingsKnobOverrides::fromBSON(BSON("testIntKnobWire" << 5)));
    ASSERT_THROWS_CODE(service().validateQueryKnobs(expCtx->getOperationContext(), settings),
                       DBException,
                       12324800);
}

// A user write with a knob that is being downgraded away must be rejected during the whole FCV
// transition; otherwise it can be persisted behind the downgrade migration's stripping pass and
// survive at the downgraded FCV.
TEST_F(QuerySettingsValidationTestFixture, ValidateQueryKnobsRejectsKnobsMidDowngrade) {
    QueryFCVEnvironmentForTest::setUp();
    // (Generic FCV reference): FCV-gated query knob validation test.
    unittest::EnsureFCV fcv(multiversion::GenericFCV::kDowngradingFromLatestToLastLTS);
    unittest::ServerParameterGuard featureFlagGuard("featureFlagPqsQueryKnobs", true);

    QuerySettings settings;
    settings.setQueryKnobs(QuerySettingsKnobOverrides::fromBSON(BSON("testIntKnobWire" << 5)));
    ASSERT_THROWS(service().validateQueryKnobs(expCtx->getOperationContext(), settings),
                  DBException);
}

TEST_F(QuerySettingsValidationTestFixture, ValidateQueryKnobsRejectsKnobsOnLowerStableFcv) {
    QueryFCVEnvironmentForTest::setUp();
    // (Generic FCV reference): FCV-gated query knob validation test.
    unittest::EnsureFCV fcv(multiversion::GenericFCV::kLastLTS);
    unittest::ServerParameterGuard featureFlagGuard("featureFlagPqsQueryKnobs", true);

    QuerySettings settings;
    settings.setQueryKnobs(QuerySettingsKnobOverrides::fromBSON(BSON("testIntKnobWire" << 5)));
    ASSERT_THROWS(service().validateQueryKnobs(expCtx->getOperationContext(), settings),
                  DBException);
}

TEST_F(QuerySettingsValidationTestFixture, ValidateRejectsKnobOverrideParseErrors) {
    QuerySettings settings;
    settings.setQueryKnobs(QuerySettingsKnobOverrides::fromBSON(BSON("totallyUnknownKnob" << 1)));
    ASSERT_THROWS_CODE(service().validateQuerySettings(settings), DBException, 12194501);
}

}  // namespace
}  // namespace mongo::query_settings
