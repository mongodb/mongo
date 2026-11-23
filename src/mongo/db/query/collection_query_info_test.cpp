// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/collection_query_info.h"

#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/json.h"
#include "mongo/db/index_builds/index_build_test_helpers.h"
#include "mongo/db/index_builds/index_builds_coordinator.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/pipeline/expression_context_for_test.h"
#include "mongo/db/query/compiler/ce/sampling/sampling_test_utils.h"
#include "mongo/db/query/plan_yield_policy_sbe.h"
#include "mongo/db/shard_role/shard_catalog/catalog_raii.h"
#include "mongo/db/shard_role/shard_catalog/catalog_test_fixture.h"
#include "mongo/db/shard_role/shard_role.h"
#include "mongo/db/storage/write_unit_of_work.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
namespace mongo {
namespace {

CollectionOrViewAcquisition acquireCollectionForRead(OperationContext* opCtx,
                                                     const NamespaceString& nss) {
    return acquireCollectionOrView(
        opCtx,
        CollectionOrViewAcquisitionRequest::fromOpCtx(opCtx, nss, AcquisitionPrerequisites::kWrite),
        LockMode::MODE_IX);
}

class CollectionQueryInfoTest : public CatalogTestFixture {
public:
    void setUp() override {
        _kTestNss = NamespaceString::createNamespaceString_forTest("TestDB", "TestColl");
        CatalogTestFixture::setUp();
    }

    void createIndexOnEmptyCollection(const BSONObj& spec) {
        ASSERT_OK(storageInterface()->createCollection(
            operationContext(), _kTestNss, CollectionOptions()));
        WriteUnitOfWork wuow(operationContext());
        auto coll = acquireCollection(
            operationContext(),
            CollectionAcquisitionRequest(_kTestNss,
                                         PlacementConcern(boost::none, ShardVersion::UNTRACKED()),
                                         repl::ReadConcernArgs::get(operationContext()),
                                         AcquisitionPrerequisites::kWrite),
            MODE_X);
        CollectionWriter collectionWriter(operationContext(), &coll);
        IndexBuildsCoordinator::createIndexesOnEmptyCollection(
            operationContext(), collectionWriter, {spec}, /* fromMigrate */ false);
        wuow.commit();
    }

    void createCollectionWithSchemaTypeInfo(const CollectionOptions& options) {
        unittest::ServerParameterGuard featureFlag{"featureFlagQueryTypeInference", true};
        ASSERT_OK(storageInterface()->createCollection(operationContext(), _kTestNss, options));
    }

    void insertDocuments(const NamespaceString& nss, const std::vector<BSONObj> docs) {
        std::vector<InsertStatement> inserts{docs.begin(), docs.end()};
        const auto batchSize = 50000;

        const auto coll = acquireCollection(
            operationContext(),
            CollectionAcquisitionRequest(nss,
                                         PlacementConcern(boost::none, ShardVersion::UNTRACKED()),
                                         repl::ReadConcernArgs::get(operationContext()),
                                         AcquisitionPrerequisites::kWrite),
            MODE_IX);
        {
            size_t currentInsertion = 0;
            while (currentInsertion < inserts.size()) {
                WriteUnitOfWork wuow{operationContext()};

                int insertionsBeforeCommit = 0;
                while (true) {
                    ASSERT_OK(collection_internal::insertDocument(operationContext(),
                                                                  coll.getCollectionPtr(),
                                                                  inserts[currentInsertion],
                                                                  /*opDebug=*/nullptr));
                    insertionsBeforeCommit++;
                    currentInsertion++;

                    if (insertionsBeforeCommit > batchSize || currentInsertion == inserts.size()) {
                        insertionsBeforeCommit = 0;
                        break;
                    }
                }
                wuow.commit();
            }
        }
    }


    void dropIndex(OperationContext* opCtx,
                   const NamespaceString& nss,
                   const std::string& idxName) {
        AutoGetDb autoDb(opCtx, nss.dbName(), MODE_IX);
        Lock::CollectionLock collLock(opCtx, nss, MODE_X);
        WriteUnitOfWork wuow{opCtx};
        CollectionWriter coll{opCtx, nss};
        auto writableEntry =
            coll.getWritableCollection(opCtx)->getIndexCatalog()->getWritableEntryByName(opCtx,
                                                                                         idxName);
        ASSERT(writableEntry);
        ASSERT_OK(coll.getWritableCollection(opCtx)->getIndexCatalog()->dropIndexEntry(
            opCtx, coll.getWritableCollection(opCtx), writableEntry));
        wuow.commit();
    }

    CollectionAcquisition acquireForMetadataWrite() {
        return acquireCollection(
            operationContext(),
            CollectionAcquisitionRequest(_kTestNss,
                                         PlacementConcern(boost::none, ShardVersion::UNTRACKED()),
                                         repl::ReadConcernArgs::get(operationContext()),
                                         AcquisitionPrerequisites::kWrite),
            MODE_X);
    }

    std::shared_ptr<const SchemaTypeInfo> readSchemaTypeInfo() {
        const auto coll = acquireCollectionForRead(operationContext(), _kTestNss);
        return CollectionQueryInfo::get(coll.getCollection().getCollectionPtr())
            .getSchemaTypeInfo();
    }

    NamespaceString _kTestNss;
};

TEST_F(CollectionQueryInfoTest, SchemaTypeInfoIsBuiltDuringCollectionInitialization) {
    unittest::ServerParameterGuard featureFlag{"featureFlagQueryTypeInference", true};
    CollectionOptions options;
    options.validator = BSON("a" << BSON("$type" << "string"));
    options.validationLevel = ValidationLevelEnum::constraint;
    ASSERT_OK(storageInterface()->createCollection(operationContext(), _kTestNss, options));
    const auto coll = acquireCollectionForRead(operationContext(), _kTestNss);
    const auto schemaTypeInfo =
        CollectionQueryInfo::get(coll.getCollection().getCollectionPtr()).getSchemaTypeInfo();
    ASSERT_TRUE(schemaTypeInfo->getRootType().getField("a").hasType(BSONType::string));
}

TEST_F(CollectionQueryInfoTest, SchemaTypeInfoChangesOnValidationLevelTransition) {
    unittest::ServerParameterGuard featureFlag{"featureFlagQueryTypeInference", true};
    CollectionOptions options;
    options.validator = BSON("a" << BSON("$type" << "string"));
    options.validationLevel = ValidationLevelEnum::constraint;
    ASSERT_OK(storageInterface()->createCollection(operationContext(), _kTestNss, options));
    const auto oldSchemaTypeInfo = readSchemaTypeInfo();
    ASSERT_TRUE(oldSchemaTypeInfo->getRootType().getField("a").hasType(BSONType::string));
    {
        WriteUnitOfWork wuow(operationContext());
        auto coll = acquireForMetadataWrite();
        CollectionWriter collectionWriter(operationContext(), &coll);
        auto writableColl = collectionWriter.getWritableCollection(operationContext());
        // The validator is immutable at 'constraint', so it can only be replaced below that level.
        ASSERT_OK(writableColl->updateValidator(operationContext(),
                                                BSON("a" << BSON("$type" << "number")),
                                                ValidationLevelEnum::strict,
                                                boost::none));
        auto& collectionQueryInfo = CollectionQueryInfo::get(writableColl);
        collectionQueryInfo.rebuildSchemaTypeInfo(operationContext(), writableColl);
        const auto rebuilt = collectionQueryInfo.getSchemaTypeInfo();
        // Dropping below 'constraint' validation level yields an unconstrained schema.
        ASSERT_EQ(rebuilt->getRootType(), pipeline::type_system::Type::anyObject());
        // Rebuilding again with the same inferred root type is idempotent and does not republish
        // a new snapshot.
        collectionQueryInfo.rebuildSchemaTypeInfo(operationContext(), writableColl);
        ASSERT_EQ(collectionQueryInfo.getSchemaTypeInfo().get(), rebuilt.get());
        wuow.commit();
    }
    const auto newSchemaTypeInfo = readSchemaTypeInfo();
    ASSERT_EQ(newSchemaTypeInfo->getRootType(), pipeline::type_system::Type::anyObject());
}

TEST_F(CollectionQueryInfoTest, SchemaTypeInfoChangesWhenUpgradingToConstraint) {
    unittest::ServerParameterGuard featureFlag{"featureFlagQueryTypeInference", true};
    CollectionOptions options;
    options.validator = BSON("a" << BSON("$type" << "string"));
    options.validationLevel = ValidationLevelEnum::strict;
    ASSERT_OK(storageInterface()->createCollection(operationContext(), _kTestNss, options));
    const auto oldSchemaTypeInfo = readSchemaTypeInfo();
    ASSERT_TRUE(oldSchemaTypeInfo->getRootType() == pipeline::type_system::Type::anyObject());
    {
        WriteUnitOfWork wuow(operationContext());
        auto coll = acquireForMetadataWrite();
        CollectionWriter collectionWriter(operationContext(), &coll);
        auto writableColl = collectionWriter.getWritableCollection(operationContext());
        ASSERT_OK(writableColl->setValidationOptions(operationContext(),
                                                     boost::none,
                                                     boost::none,
                                                     boost::none,
                                                     true /* prepareConstraintValidationLevel */));
        ASSERT_OK(writableColl->setValidationOptions(
            operationContext(), ValidationLevelEnum::constraint, boost::none, boost::none));
        CollectionQueryInfo::get(writableColl)
            .rebuildSchemaTypeInfo(operationContext(), writableColl);
        wuow.commit();
    }
    const auto newSchemaTypeInfo = readSchemaTypeInfo();
    ASSERT_TRUE(newSchemaTypeInfo->getRootType().getField("a").hasType(BSONType::string));
}

TEST_F(CollectionQueryInfoTest, PathArraynessUpdatesForCreateIndexOnEmptyCollection) {
    ExpressionContextForTest expCtx = ExpressionContextForTest();
    unittest::ServerParameterGuard featureFlag{"featureFlagPathArrayness", true};
    auto indexA = BSON("v" << 2 << "name" << "a_1" << "key" << BSON("a" << 1) << "unique" << false);
    createIndexOnEmptyCollection(indexA);

    // Re-acquire collection after DDL op.
    const auto coll = acquireCollectionForRead(operationContext(), _kTestNss);
    const auto pathArrayness =
        CollectionQueryInfo::get(coll.getCollection().getCollectionPtr()).getPathArrayness();
    ASSERT_FALSE(pathArrayness.get()->canPathBeArray("a", &expCtx));
}

TEST_F(CollectionQueryInfoTest, PathArraynessUpdatesForCreateIndex) {
    ExpressionContextForTest expCtx = ExpressionContextForTest();
    unittest::ServerParameterGuard featureFlag{"featureFlagPathArrayness", true};
    std::vector<BSONObj> docs;
    for (int i = 0; i < 100; ++i) {
        docs.push_back(BSON("_id" << i << "a" << i));
    }
    ce::createCollAndInsertDocuments(operationContext(), _kTestNss, docs);

    auto indexA = BSON("a" << 1);
    ASSERT_OK(mongo::createIndex(operationContext(), _kTestNss.ns_forTest(), indexA));

    {
        const auto coll = acquireCollectionForRead(operationContext(), _kTestNss);
        const auto pathArrayness =
            CollectionQueryInfo::get(coll.getCollection().getCollectionPtr()).getPathArrayness();
        // "a" is not multi-key at this point.
        ASSERT_FALSE(pathArrayness.get()->canPathBeArray("a", &expCtx));
    }
}

TEST_F(CollectionQueryInfoTest, SparseIndexDoesNotContributeToPathArrayness) {
    unittest::ServerParameterGuard featureFlag{"featureFlagPathArrayness", true};
    ExpressionContextForTest expCtx;
    auto spec = BSON("v" << 2 << "name" << "a_1_b_1" << "key" << BSON("a" << 1 << "b" << 1)
                         << "sparse" << true);
    createIndexOnEmptyCollection(spec);

    uint64_t epochBefore;
    {
        auto coll = acquireCollectionForRead(operationContext(), _kTestNss);
        auto paths =
            CollectionQueryInfo::get(coll.getCollection().getCollectionPtr()).getPathArrayness();
        EXPECT_TRUE(paths->canPathBeArray("a", &expCtx));
        EXPECT_TRUE(paths->canPathBeArray("b", &expCtx));
        epochBefore = paths->epoch();
    }

    insertDocuments(_kTestNss, {BSON("_id" << 0 << "a" << BSON_ARRAY(1) << "b" << 1)});
    {
        auto coll = acquireCollectionForRead(operationContext(), _kTestNss);
        auto paths =
            CollectionQueryInfo::get(coll.getCollection().getCollectionPtr()).getPathArrayness();
        EXPECT_TRUE(paths->canPathBeArray("a", &expCtx));
        EXPECT_TRUE(paths->canPathBeArray("b", &expCtx));
        EXPECT_EQ(paths->epoch(), epochBefore);
    }

    {
        WriteUnitOfWork wuow{operationContext()};
        auto coll = acquireForMetadataWrite();
        CollectionWriter collectionWriter{operationContext(), &coll};
        auto* collection = collectionWriter.getWritableCollection(operationContext());
        auto& info = CollectionQueryInfo::get(collection);
        info.rebuildPathArrayness(operationContext(), collection);
        auto paths = info.getPathArrayness();
        EXPECT_TRUE(paths->canPathBeArray("a", &expCtx));
        EXPECT_TRUE(paths->canPathBeArray("b", &expCtx));
        wuow.commit();
    }
}

TEST_F(CollectionQueryInfoTest, PathArraynessUpdatesForMultikeyChange) {
    ExpressionContextForTest expCtx = ExpressionContextForTest();
    unittest::ServerParameterGuard featureFlag{"featureFlagPathArrayness", true};
    std::vector<BSONObj> docs;
    for (int i = 0; i < 100; ++i) {
        docs.push_back(BSON("_id" << i << "a" << i << "b" << 0));
    }
    ce::createCollAndInsertDocuments(operationContext(), _kTestNss, docs);

    // Create index on "a" and "b" so we have multikey information.
    auto indexAB = BSON("a" << 1 << "b" << 1);
    ASSERT_OK(mongo::createIndex(operationContext(), _kTestNss.ns_forTest(), indexAB));

    {
        const auto coll = acquireCollectionForRead(operationContext(), _kTestNss);
        const auto pathArrayness =
            CollectionQueryInfo::get(coll.getCollection().getCollectionPtr()).getPathArrayness();
        // "a" is not multi-key at this point.
        ASSERT_FALSE(pathArrayness.get()->canPathBeArray("a", &expCtx));
    }

    // Make "a" multikey but inserting a doc where "a" is multikey.
    const auto multikeyADoc = BSON("_id" << 100 << "a" << BSON_ARRAY(1));
    insertDocuments(_kTestNss, {multikeyADoc});
    {
        const auto coll = acquireCollectionForRead(operationContext(), _kTestNss);
        const auto pathArrayness =
            CollectionQueryInfo::get(coll.getCollection().getCollectionPtr()).getPathArrayness();
        pathArrayness->visualizeTrie_forTest();
        // "a" is now mulitkey.
        ASSERT_TRUE(pathArrayness.get()->canPathBeArray("a", &expCtx));
        ASSERT_FALSE(pathArrayness.get()->canPathBeArray("b", &expCtx));
    }

    // Now make "b" multikey as well.
    const auto multikeyBDoc = BSON("_id" << 101 << "a" << 1 << "b" << BSON_ARRAY(1));
    insertDocuments(_kTestNss, {multikeyBDoc});

    {
        const auto coll = acquireCollectionForRead(operationContext(), _kTestNss);
        const auto pathArrayness =
            CollectionQueryInfo::get(coll.getCollection().getCollectionPtr()).getPathArrayness();
        // Both "a" and "b" are now mulitkey.
        ASSERT_TRUE(pathArrayness.get()->canPathBeArray("a", &expCtx));
        ASSERT_TRUE(pathArrayness.get()->canPathBeArray("b", &expCtx));
    }
}

TEST_F(CollectionQueryInfoTest, PathArraynessUpdatesForDropIndex) {
    ExpressionContextForTest expCtx = ExpressionContextForTest();
    unittest::ServerParameterGuard featureFlag{"featureFlagPathArrayness", true};
    std::vector<BSONObj> docs;
    for (int i = 0; i < 100; ++i) {
        docs.push_back(BSON("_id" << i << "b" << i));
    }
    ce::createCollAndInsertDocuments(operationContext(), _kTestNss, docs);

    {
        const auto coll = acquireCollectionForRead(operationContext(), _kTestNss);
        const auto pathArrayness =
            CollectionQueryInfo::get(coll.getCollection().getCollectionPtr()).getPathArrayness();
        // "b" index does not exist yet.
        ASSERT_TRUE(pathArrayness.get()->canPathBeArray("b", &expCtx));
    }


    auto indexB = BSON("b" << 1);
    ASSERT_OK(mongo::createIndex(operationContext(), _kTestNss.ns_forTest(), indexB));
    {
        const auto coll = acquireCollectionForRead(operationContext(), _kTestNss);
        const auto pathArrayness =
            CollectionQueryInfo::get(coll.getCollection().getCollectionPtr()).getPathArrayness();
        // "b" index does exist here.
        ASSERT_FALSE(pathArrayness.get()->canPathBeArray("b", &expCtx));
    }

    dropIndex(operationContext(), _kTestNss, "b_1");
    {
        const auto coll = acquireCollectionForRead(operationContext(), _kTestNss);
        const auto pathArrayness =
            CollectionQueryInfo::get(coll.getCollection().getCollectionPtr()).getPathArrayness();
        // "b" is dropped so we assume "b" is an array to be conservative.
        ASSERT_TRUE(pathArrayness.get()->canPathBeArray("b", &expCtx));
    }
}

TEST_F(CollectionQueryInfoTest, PathArraynessUpdatesForMultipleIndexes) {
    ExpressionContextForTest expCtx = ExpressionContextForTest();
    unittest::ServerParameterGuard featureFlag{"featureFlagPathArrayness", true};
    std::vector<BSONObj> docs;
    for (int i = 0; i < 100; ++i) {
        docs.push_back(BSON("_id" << i << "a" << i << "b" << i));
    }
    ce::createCollAndInsertDocuments(operationContext(), _kTestNss, docs);

    auto indexA = BSON("a" << 1);
    ASSERT_OK(mongo::createIndex(operationContext(), _kTestNss.ns_forTest(), indexA));

    {
        const auto coll = acquireCollectionForRead(operationContext(), _kTestNss);
        const auto pathArrayness =
            CollectionQueryInfo::get(coll.getCollection().getCollectionPtr()).getPathArrayness();
        // "a" is not multi-key at this point.
        ASSERT_FALSE(pathArrayness.get()->canPathBeArray("a", &expCtx));
        ASSERT_TRUE(pathArrayness.get()->canPathBeArray("b", &expCtx));
    }
    // Create index on "b".
    auto indexB = BSON("b" << 1);
    ASSERT_OK(mongo::createIndex(operationContext(), _kTestNss.ns_forTest(), indexB));
    {
        const auto coll = acquireCollectionForRead(operationContext(), _kTestNss);
        const auto pathArrayness =
            CollectionQueryInfo::get(coll.getCollection().getCollectionPtr()).getPathArrayness();
        // "a" is not multi-key at this point.
        ASSERT_FALSE(pathArrayness.get()->canPathBeArray("a", &expCtx));
        // We created index on "b" and can now see that "b" is not multi-key.
        ASSERT_FALSE(pathArrayness.get()->canPathBeArray("b", &expCtx));
    }
}
TEST_F(CollectionQueryInfoTest, PathArraynessUpdateForSetMultikeyIncrementsEpoch) {
    unittest::ServerParameterGuard featureFlag{"featureFlagPathArrayness", true};
    std::vector<BSONObj> docs;
    for (int i = 0; i < 10; ++i) {
        docs.push_back(BSON("_id" << i << "a" << i));
    }
    ce::createCollAndInsertDocuments(operationContext(), _kTestNss, docs);
    ASSERT_OK(mongo::createIndex(operationContext(), _kTestNss.ns_forTest(), BSON("a" << 1)));

    uint64_t epochBefore;
    {
        const auto coll = acquireCollectionForRead(operationContext(), _kTestNss);
        epochBefore = CollectionQueryInfo::get(coll.getCollection().getCollectionPtr())
                          .getPathArrayness()
                          ->epoch();
    }

    insertDocuments(_kTestNss, {BSON("_id" << 100 << "a" << BSON_ARRAY(1 << 2))});

    {
        const auto coll = acquireCollectionForRead(operationContext(), _kTestNss);
        ASSERT_EQ(CollectionQueryInfo::get(coll.getCollection().getCollectionPtr())
                      .getPathArrayness()
                      ->epoch(),
                  epochBefore + 1);
    }
}

TEST_F(CollectionQueryInfoTest, SchemaTypeInfoUsesConstraintValidator) {
    CollectionOptions options;
    options.validator = fromjson("{$jsonSchema: {properties: {x: {bsonType: 'string'}}}}");
    options.validationLevel = ValidationLevelEnum::constraint;
    createCollectionWithSchemaTypeInfo(options);

    const auto coll = acquireCollectionForRead(operationContext(), _kTestNss);
    const auto schemaTypeInfo =
        CollectionQueryInfo::get(coll.getCollection().getCollectionPtr()).getSchemaTypeInfo();
    ASSERT_TRUE(schemaTypeInfo->getPathType(FieldRef("x")).hasType(BSONType::string));
    ASSERT_FALSE(schemaTypeInfo->getPathType(FieldRef("x")).hasType(BSONType::object));
}

TEST_F(CollectionQueryInfoTest, RebuildSchemaTypeInfoDirectly) {
    CollectionOptions options;
    options.validator = fromjson("{$jsonSchema: {properties: {x: {bsonType: 'string'}}}}");
    options.validationLevel = ValidationLevelEnum::constraint;
    createCollectionWithSchemaTypeInfo(options);

    const auto coll = acquireCollectionForRead(operationContext(), _kTestNss);
    CollectionQueryInfo collectionQueryInfo;

    collectionQueryInfo.rebuildSchemaTypeInfo(operationContext(),
                                              coll.getCollection().getCollectionPtr().get());

    const auto schemaTypeInfo = collectionQueryInfo.getSchemaTypeInfo();
    ASSERT_TRUE(schemaTypeInfo->getPathType(FieldRef("x")).hasType(BSONType::string));
    ASSERT_FALSE(schemaTypeInfo->getPathType(FieldRef("x")).hasType(BSONType::object));

    // Rebuilding with identical schema constraints, assert they are identical.
    collectionQueryInfo.rebuildSchemaTypeInfo(operationContext(),
                                              coll.getCollection().getCollectionPtr().get());
    ASSERT_EQ(schemaTypeInfo, collectionQueryInfo.getSchemaTypeInfo());

    // Invalidation changes the inferred type from string to anyObject.
    collectionQueryInfo.invalidateSchemaTypeInfo();
    ASSERT_TRUE(collectionQueryInfo.getSchemaTypeInfo()->getRootType() ==
                pipeline::type_system::Type::anyObject());
}

TEST_F(CollectionQueryInfoTest, SchemaTypeInfoWithoutValidatorRemainsAnyObject) {
    createCollectionWithSchemaTypeInfo(CollectionOptions());

    const auto coll = acquireCollectionForRead(operationContext(), _kTestNss);
    const auto schemaTypeInfo =
        CollectionQueryInfo::get(coll.getCollection().getCollectionPtr()).getSchemaTypeInfo();
    ASSERT_TRUE(schemaTypeInfo->getPathType(FieldRef("x")) == pipeline::type_system::Type::any());
}

TEST_F(CollectionQueryInfoTest, SchemaTypeInfoIgnoresNonConstraintValidator) {
    CollectionOptions options;
    options.validator = BSON("x" << BSON("$type" << "string"));
    options.validationLevel = ValidationLevelEnum::moderate;
    createCollectionWithSchemaTypeInfo(options);

    const auto coll = acquireCollectionForRead(operationContext(), _kTestNss);
    const auto schemaTypeInfo =
        CollectionQueryInfo::get(coll.getCollection().getCollectionPtr()).getSchemaTypeInfo();
    ASSERT_TRUE(schemaTypeInfo->getPathType(FieldRef("x")) == pipeline::type_system::Type::any());
}

TEST_F(CollectionQueryInfoTest, SchemaTypeInfoIgnoresInvalidConstraintValidator) {
    CollectionOptions options;
    options.validator = BSON("x" << BSON("$unsupportedOperator" << 1));
    options.validationLevel = ValidationLevelEnum::constraint;
    createCollectionWithSchemaTypeInfo(options);

    const auto coll = acquireCollectionForRead(operationContext(), _kTestNss);
    const auto schemaTypeInfo =
        CollectionQueryInfo::get(coll.getCollection().getCollectionPtr()).getSchemaTypeInfo();
    ASSERT_TRUE(schemaTypeInfo->getPathType(FieldRef("x")) == pipeline::type_system::Type::any());
}

class MultipleCollectionSchemaCheckerTest : public CollectionQueryInfoTest {
public:
    using Type = pipeline::type_system::Type;

    void tearDown() override {
        // The acquisition holds locks and must be released before the fixture destroys the opCtx.
        _acquisition.reset();
        CollectionQueryInfoTest::tearDown();
    }

    static std::shared_ptr<const SchemaTypeInfo> infoWithX(BSONType xType) {
        return std::make_shared<const SchemaTypeInfo>(
            Type::object({{"x", Type(xType, pipeline::type_system::Extent::kAll)}},
                         pipeline::type_system::Open::kYes));
    }

    PlanYieldPolicySBE::MultipleCollectionSchemaChecker makeChecker(
        CollectionSchemaChecker perNssChecker,
        std::shared_ptr<const SchemaTypeInfo>* currentInfo,
        bool registerNss = true) {
        createCollectionWithSchemaTypeInfo(CollectionOptions());
        _acquisition.emplace(acquireCollection(
            operationContext(),
            CollectionAcquisitionRequest(_kTestNss,
                                         PlacementConcern(boost::none, ShardVersion::UNTRACKED()),
                                         repl::ReadConcernArgs::get(operationContext()),
                                         AcquisitionPrerequisites::kRead),
            MODE_IS));
        stdx::unordered_map<NamespaceString, CollectionSchemaChecker> perNss;
        if (registerNss) {
            perNss.emplace(_kTestNss, std::move(perNssChecker));
        }
        return {MultipleCollectionAccessor{*_acquisition},
                std::move(perNss),
                [currentInfo](const CollectionPtr&) {
                    return *currentInfo;
                }};
    }

    boost::optional<CollectionAcquisition> _acquisition;
};

TEST_F(MultipleCollectionSchemaCheckerTest, DoesNotKillWhenTheSchemaRemainsSame) {
    auto info = infoWithX(BSONType::string);
    auto checker = makeChecker(CollectionSchemaChecker{}, &info);
    checker.uassertIfInvalidatedAndSyncSchema();
    checker.uassertIfInvalidatedAndSyncSchema();
    const auto previousInfo = info;
    info = infoWithX(BSONType::string);
    ASSERT_NE(previousInfo, info);
    checker.uassertIfInvalidatedAndSyncSchema();
}

TEST_F(MultipleCollectionSchemaCheckerTest, KillsWhenTheSchemaChanges) {
    auto info = infoWithX(BSONType::string);
    auto checker = makeChecker(CollectionSchemaChecker{}, &info);
    checker.uassertIfInvalidatedAndSyncSchema();
    info = infoWithX(BSONType::numberInt);
    ASSERT_THROWS_WHAT(checker.uassertIfInvalidatedAndSyncSchema(),
                       DBException,
                       "query plan killed :: collection schema metadata changed during yield: "
                       "namespace=TestDB.TestColl");
}

TEST_F(MultipleCollectionSchemaCheckerTest, KillsWhenTheSchemaBecomesUnconstrained) {
    auto info = infoWithX(BSONType::string);
    auto checker = makeChecker(CollectionSchemaChecker{}, &info);
    checker.uassertIfInvalidatedAndSyncSchema();
    info = std::make_shared<const SchemaTypeInfo>();
    ASSERT_THROWS_CODE(
        checker.uassertIfInvalidatedAndSyncSchema(), DBException, ErrorCodes::QueryPlanKilled);
}

TEST_F(MultipleCollectionSchemaCheckerTest, IgnoresACollectionWithoutARegisteredChecker) {
    auto info = infoWithX(BSONType::string);
    auto checker = makeChecker(CollectionSchemaChecker{}, &info, /*registerNss=*/false);
    checker.uassertIfInvalidatedAndSyncSchema();
    info = infoWithX(BSONType::numberInt);
    checker.uassertIfInvalidatedAndSyncSchema();
}
}  // namespace
}  // namespace mongo

