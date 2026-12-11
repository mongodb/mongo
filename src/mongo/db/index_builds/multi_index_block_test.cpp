// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/index_builds/multi_index_block.h"

#include "mongo/base/error_codes.h"
#include "mongo/db/client.h"
#include "mongo/db/collection_crud/container_write.h"
#include "mongo/db/commands/server_status/server_status_metric.h"
#include "mongo/db/dbhelpers.h"
#include "mongo/db/index/index_access_method.h"
#include "mongo/db/index/preallocated_container_pool.h"
#include "mongo/db/index_builds/multi_index_block_gen.h"
#include "mongo/db/index_builds/multi_index_block_validator.h"
#include "mongo/db/index_builds/primary_driven/util.h"
#include "mongo/db/index_builds/primary_driven_index_build_knobs_gen.h"
#include "mongo/db/index_builds/repl_index_build_state.h"
#include "mongo/db/index_builds/resumable_index_builds_common.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/op_observer/op_observer_noop.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/repl/replication_coordinator.h"
#include "mongo/db/repl/replication_coordinator_mock.h"
#include "mongo/db/repl/storage_interface.h"
#include "mongo/db/shard_role/lock_manager/lock_manager_defs.h"
#include "mongo/db/shard_role/shard_catalog/catalog_test_fixture.h"
#include "mongo/db/shard_role/shard_catalog/collection_options.h"
#include "mongo/db/shard_role/shard_catalog/index_descriptor.h"
#include "mongo/db/shard_role/shard_role.h"
#include "mongo/db/storage/container.h"
#include "mongo/db/storage/exceptions.h"
#include "mongo/db/storage/ident.h"
#include "mongo/db/storage/kv/kv_engine.h"
#include "mongo/db/storage/lazy_record_store.h"
#include "mongo/db/storage/record_store.h"
#include "mongo/db/storage/record_store_write_conflict_fail_points.h"
#include "mongo/db/storage/storage_engine.h"
#include "mongo/db/storage/write_unit_of_work.h"
#include "mongo/otel/metrics/metric_names.h"
#include "mongo/otel/metrics/metrics_test_util.h"
#include "mongo/platform/atomic.h"
#include "mongo/unittest/barrier.h"
#include "mongo/unittest/join_thread.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/processinfo.h"
#include "mongo/util/scopeguard.h"
#include "mongo/util/str.h"

#include <limits>
#include <string_view>
#include <variant>

#include <boost/optional/optional.hpp>
#include <fmt/format.h>

namespace mongo {
namespace {

/**
 * Unit test for MultiIndexBlock to verify basic functionality.
 */
class MultiIndexBlockTest : public CatalogTestFixture {
protected:
    void setUp() override;
    void tearDown() override;

    NamespaceString getNSS() const {
        return _nss;
    }

    MultiIndexBlock* getIndexer() const {
        return _indexer.get();
    }

    // On teardown, asserts that the temporary tables for all given idents exist and that these
    // temporary tables can be dropped if expected.
    void validateTempTableIdentsOnTeardown(const std::vector<std::string>& idents,
                                           bool droppable = false) {
        _tempTableIdentsToValidate = idents;
        _tempTableIdentsDroppable = droppable;
    }

private:
    NamespaceString _nss;
    std::unique_ptr<MultiIndexBlock> _indexer;
    std::vector<std::string> _tempTableIdentsToValidate;
    bool _tempTableIdentsDroppable;
};

void MultiIndexBlockTest::setUp() {
    CatalogTestFixture::setUp();

    auto service = getServiceContext();
    repl::ReplicationCoordinator::set(service,
                                      std::make_unique<repl::ReplicationCoordinatorMock>(service));

    _nss = NamespaceString::createNamespaceString_forTest("db.coll");

    CollectionOptions options;
    options.uuid = UUID::gen();

    ASSERT_OK(storageInterface()->createCollection(operationContext(), _nss, options));
    _indexer = std::make_unique<MultiIndexBlock>();
}

void MultiIndexBlockTest::tearDown() {
    _indexer = {};

    auto storageEngine = operationContext()->getServiceContext()->getStorageEngine();
    for (const auto& ident : _tempTableIdentsToValidate) {
        if (!storageEngine->getEngine()->hasIdent(
                *shard_role_details::getRecoveryUnit(operationContext()), ident)) {
            FAIL(std::string(str::stream() << "Expected storage engine to have ident: " << ident));
        };

        if (_tempTableIdentsDroppable) {
            ASSERT_OK(storageEngine->immediatelyCompletePendingDrop(operationContext(), ident));
            if (storageEngine->getEngine()->hasIdent(
                    *shard_role_details::getRecoveryUnit(operationContext()), ident)) {
                FAIL(std::string(str::stream()
                                 << "Expected storage engine to have dropped ident: " << ident));
            }
        };
    }

    CatalogTestFixture::tearDown();
}

// State produced by setUpKReplicatePrimaryDrivenBuild. Owned by the test body so assertions can
// reference the input spec idents and the per-build resume-state ident.
struct KReplicateBuildHandle {
    UUID buildUUID;
    IndexBuildInfo indexBuildInfo;
    std::string indexBuildIdent;
};

KReplicateBuildHandle setUpKReplicatePrimaryDrivenBuild(OperationContext* opCtx,
                                                        MultiIndexBlock* indexer,
                                                        CollectionAcquisition& acq,
                                                        CollectionWriter& coll,
                                                        const NamespaceString& nss);

// Check if there is a resumable index build temporary table with a persisted resume state that
// corresponds to the given index build UUID. If one matches, the ident is returned; if there are
// multiple matches or persisted states in the temporary table, this will assert.
boost::optional<std::string> findPersistedResumeState(
    OperationContext* opCtx,
    const UUID& buildUUID,
    boost::optional<IndexBuildPhaseEnum> phase = boost::none,
    boost::optional<UUID> collectionUUID = boost::none) {
    boost::optional<std::string> foundResumeIdent;
    auto storageEngine = opCtx->getServiceContext()->getStorageEngine();
    const auto idents =
        storageEngine->getEngine()->getAllIdents(*shard_role_details::getRecoveryUnit(opCtx));

    for (auto it = idents.begin(); it != idents.end(); ++it) {
        if (!ident::isInternalIdent(*it, kResumableIndexIdentStem)) {
            continue;
        }

        std::unique_ptr<RecordStore> rs = storageEngine->getEngine()->getInternalRecordStore(
            *shard_role_details::getRecoveryUnit(opCtx), *it, KeyFormat::Long);
        auto cursor = rs->getCursor(opCtx, *shard_role_details::getRecoveryUnit(opCtx));
        auto record = cursor->next();
        if (!record) {
            continue;
        }

        auto doc = record->data.toBson();
        ResumeIndexInfo resumeInfo;
        try {
            resumeInfo = ResumeIndexInfo::parse(doc, IDLParserContext("ResumeIndexInfo"));
        } catch (const DBException&) {
            continue;
        }

        if (resumeInfo.getBuildUUID() != buildUUID) {
            continue;
        }

        if (phase) {
            EXPECT_EQ(*phase, resumeInfo.getPhase());
        }

        if (collectionUUID) {
            EXPECT_EQ(*collectionUUID, resumeInfo.getCollectionUUID());
        }

        // Should not discover >1 recovery ident with a resumeInfo containing the same buildUUID, or
        // multiple documents in the recovery ident.
        EXPECT_FALSE(foundResumeIdent);
        EXPECT_FALSE(cursor->next());

        foundResumeIdent = *it;
    }

    return foundResumeIdent;
}

// Count the number of records stored in the internal record store identified by `ident`.
size_t countRecordsInIdent(OperationContext* opCtx,
                           StorageEngine* storageEngine,
                           std::string_view ident) {
    shard_role_details::getRecoveryUnit(opCtx)->abandonSnapshot();
    auto& ru = *shard_role_details::getRecoveryUnit(opCtx);
    auto rs = storageEngine->getEngine()->getInternalRecordStore(ru, ident, KeyFormat::Long);
    auto cursor = rs->getCursor(opCtx, ru);
    size_t count = 0;
    while (cursor->next())
        ++count;
    return count;
}

class MultiIndexBlockResumableTest : public MultiIndexBlockTest {
private:
    void setUp() override {
        MultiIndexBlockTest::setUp();
        _containerWritesEnabled.emplace("featureFlagContainerWrites", true);
        _pdibEnabled.emplace("featureFlagPrimaryDrivenIndexBuilds", true);
        _resumableEnabled.emplace("featureFlagResumablePrimaryDrivenIndexBuilds", true);
        static_cast<repl::ReplicationCoordinatorMock*>(
            repl::ReplicationCoordinator::get(getServiceContext()))
            ->alwaysAllowWrites(true);
    }

    boost::optional<unittest::ServerParameterGuard> _containerWritesEnabled;
    boost::optional<unittest::ServerParameterGuard> _pdibEnabled;
    boost::optional<unittest::ServerParameterGuard> _resumableEnabled;
};

TEST_F(MultiIndexBlockTest, ComputeTotalIndexBuildMaxMemoryUsage) {
    auto prevMemLimitMB = maxIndexBuildMemoryUsageMegabytes.swap(200);
    ON_BLOCK_EXIT([prevMemLimitMB] { maxIndexBuildMemoryUsageMegabytes.store(prevMemLimitMB); });

    // Byte-based values translate directly to bytes.
    auto limit = index_builds::computeTotalMaxMemoryUsage();
    EXPECT_EQ(limit.limitBytes, 200 * 1024 * 1024);
    EXPECT_EQ(limit.memUsageLimit, 200);
    EXPECT_FALSE(limit.clampedToMinimum);

    // A percentage-based value that computes beneath the minimum limit is clamped to it.
    maxIndexBuildMemoryUsageMegabytes.store(1e-9);
    limit = index_builds::computeTotalMaxMemoryUsage();
    EXPECT_EQ(limit.limitBytes, static_cast<size_t>(kMinIndexBuildMemSizeLimitBytes));
    EXPECT_TRUE(limit.clampedToMinimum);

    // An oversized byte-based value is clamped instead of converting an out-of-range double,
    // which is undefined. The clamp bound is the double rounding of size_t max, divided by 2,
    // which converts back to size_t max / 2 + 1.
    maxIndexBuildMemoryUsageMegabytes.store(1e300);
    EXPECT_EQ(index_builds::computeTotalMaxMemoryUsage().limitBytes,
              std::numeric_limits<size_t>::max() / 2 + 1);
}

TEST_F(MultiIndexBlockTest, ComputeTotalIndexBuildMaxMemoryUsageFollowsRepresentationToggles) {
    auto prevMemLimitMB = maxIndexBuildMemoryUsageMegabytes.swap(200);
    ON_BLOCK_EXIT([prevMemLimitMB] { maxIndexBuildMemoryUsageMegabytes.store(prevMemLimitMB); });

    // Byte-based value.
    EXPECT_EQ(index_builds::computeTotalMaxMemoryUsage().limitBytes, 200 * 1024 * 1024);

    // Toggled to a percentage-based value, the same re-read path returns a share of system
    // memory. This is the computation the sorter budget source re-runs at each spill boundary.
    maxIndexBuildMemoryUsageMegabytes.store(0.5);
    auto limit = index_builds::computeTotalMaxMemoryUsage();
    EXPECT_EQ(limit.limitBytes,
              static_cast<size_t>(0.5 * ProcessInfo::getMemSizeMB() * 1024 * 1024));
    EXPECT_EQ(limit.memSizeMB, ProcessInfo::getMemSizeMB());
    EXPECT_FALSE(limit.clampedToMinimum);

    // Toggled back to byte-based.
    maxIndexBuildMemoryUsageMegabytes.store(10);
    EXPECT_EQ(index_builds::computeTotalMaxMemoryUsage().limitBytes, 10 * 1024 * 1024);
}

TEST_F(MultiIndexBlockTest, CommitWithoutInsertingDocuments) {
    auto indexer = getIndexer();

    auto coll = acquireCollection(
        operationContext(),
        CollectionAcquisitionRequest(getNSS(),
                                     PlacementConcern::kPretendUnsharded,
                                     repl::ReadConcernArgs::get(operationContext()),
                                     AcquisitionPrerequisites::kWrite),
        MODE_X);
    CollectionWriter collWriter(operationContext(), &coll);

    auto specs = unittest::assertGet(indexer->init(operationContext(),
                                                   collWriter,
                                                   {},
                                                   MultiIndexBlock::kNoopOnInitFn,
                                                   MultiIndexBlock::InitMode::SteadyState,
                                                   boost::none));
    EXPECT_EQ(0U, specs.size());

    ASSERT_OK(indexer->dumpInsertsFromBulk(operationContext(), coll));
    ASSERT_OK(indexer->checkConstraints(operationContext(), coll.getCollectionPtr()));

    {
        WriteUnitOfWork wunit(operationContext());
        ASSERT_OK(indexer->commit(operationContext(),
                                  collWriter.getWritableCollection(operationContext()),
                                  MultiIndexBlock::kNoopOnCreateEachFn,
                                  MultiIndexBlock::kNoopOnCommitFn));
        wunit.commit();
    }
}

TEST_F(MultiIndexBlockTest, CommitAfterInsertingSingleDocument) {
    auto indexer = getIndexer();

    auto coll = acquireCollection(
        operationContext(),
        CollectionAcquisitionRequest(getNSS(),
                                     PlacementConcern::kPretendUnsharded,
                                     repl::ReadConcernArgs::get(operationContext()),
                                     AcquisitionPrerequisites::kWrite),
        MODE_X);
    CollectionWriter collWriter(operationContext(), &coll);

    auto specs = unittest::assertGet(indexer->init(operationContext(),
                                                   collWriter,
                                                   {},
                                                   MultiIndexBlock::kNoopOnInitFn,
                                                   MultiIndexBlock::InitMode::InitialSync,
                                                   boost::none));
    EXPECT_EQ(0U, specs.size());

    ASSERT_OK(indexer->insertSingleDocumentForInitialSyncOrRecovery(
        operationContext(),
        coll.getCollectionPtr(),
        {},
        {},
        /*saveCursorBeforeWrite=*/[]() {},
        /*restoreCursorAfterWrite=*/[]() {}));
    ASSERT_OK(indexer->dumpInsertsFromBulk(operationContext(), coll));
    ASSERT_OK(indexer->checkConstraints(operationContext(), coll.getCollectionPtr()));

    {
        WriteUnitOfWork wunit(operationContext());
        ASSERT_OK(indexer->commit(operationContext(),
                                  collWriter.getWritableCollection(operationContext()),
                                  MultiIndexBlock::kNoopOnCreateEachFn,
                                  MultiIndexBlock::kNoopOnCommitFn));
        wunit.commit();
    }

    // abort() should have no effect after the index build is committed.
    indexer->abortIndexBuild(operationContext(), collWriter, MultiIndexBlock::kNoopOnCleanUpFn);
}

// The bulk commit of a unique index wraps IndexBuildInterceptor::recordDuplicateKey in a
// writeConflictRetry block. Verify that a storage engine write conflict on that write is retried
// and that the duplicate is persisted exactly once in the constraint-violations ident.
TEST_F(MultiIndexBlockResumableTest, DuplicateKeyRecordingSurvivesWriteConflict) {
    auto* opCtx = operationContext();
    // Batch size >1 keeps both keys in the same in-memory batch, so the recordDuplicateKey insert
    // is the first time the WCE will hit.
    unittest::ServerParameterGuard insertionBatchSize{
        "primaryDrivenIndexBuildIndexInsertionBatchSize", 5};
    auto indexer = getIndexer();
    indexer->setBuildUUID(UUID::gen());
    indexer->setIndexBuildMethod(IndexBuildMethodEnum::kPrimaryDriven);
    indexer->setContainerWriteBehavior(ContainerWriteBehavior::kReplicate);
    // isResumable=false avoids periodic _writeStateToContainer callbacks during the load phase
    // that could fire on the armed WCE before the duplicate-recording write.
    indexer->setIsResumable(false);

    AutoGetCollection autoColl(opCtx, getNSS(), MODE_X);
    CollectionWriter coll(opCtx, autoColl);

    // Two records with identical `a` values: after sorting in the bulk loader they are adjacent
    // duplicates, which triggers onDuplicateKeyInserted on the second key.
    {
        WriteUnitOfWork wuow(opCtx);
        ASSERT_OK(Helpers::insert(opCtx, *autoColl, BSON("_id" << 0 << "a" << 1)));
        ASSERT_OK(Helpers::insert(opCtx, *autoColl, BSON("_id" << 1 << "a" << 1)));
        wuow.commit();
    }

    auto* storageEngine = opCtx->getServiceContext()->getStorageEngine();
    IndexBuildInfo indexBuildInfo(BSON("v" << static_cast<int>(IndexConfig::kLatestIndexVersion)
                                           << "key" << BSON("a" << 1) << "name"
                                           << "a_1"
                                           << "unique" << true),
                                  "index-1",
                                  *storageEngine);
    ASSERT_TRUE(indexBuildInfo.constraintViolationsIdent);

    ASSERT_OK(indexer
                  ->init(opCtx,
                         coll,
                         {indexBuildInfo},
                         MultiIndexBlock::kNoopOnInitFn,
                         MultiIndexBlock::InitMode::SteadyState,
                         boost::none)
                  .getStatus());

    // Arm a WCE to fire exactly once. With two in-memory docs the sorter does not
    // spill during the scan, and with kReplicate the bulk commit accumulates both keys into one
    // batch before flushing, so the first write reaching the WCE check is the recordDuplicateKey
    // insert inside writeConflictRetry("recordingDuplicateKey").
    {
        auto failPoint = enableWriteConflictForWrites(
            FailPoint::ModeOptions{.mode = FailPoint::Mode::nTimes, .val = 1});
        ASSERT_OK(indexer->insertAllDocumentsInCollection(opCtx, getNSS()));
        EXPECT_EQ(1, failPoint->wait())
            << "Expected exactly one WCE during the duplicate-key recording retry";
    }

    // Count records directly in the constraint-violations ident: a read-based assertion would
    // still pass if a buggy retry inserted the duplicate twice.
    EXPECT_EQ(1u,
              countRecordsInIdent(opCtx, storageEngine, *indexBuildInfo.constraintViolationsIdent));

    indexer->abortIndexBuild(opCtx, coll, MultiIndexBlock::kNoopOnCleanUpFn);
}

TEST_F(MultiIndexBlockTest, AbortWithoutCleanupAfterInsertingSingleDocument) {
    auto indexer = getIndexer();

    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);
    CollectionWriter coll(operationContext(), &acq);

    auto specs = unittest::assertGet(indexer->init(operationContext(),
                                                   coll,
                                                   {},
                                                   MultiIndexBlock::kNoopOnInitFn,
                                                   MultiIndexBlock::InitMode::InitialSync,
                                                   boost::none));
    EXPECT_EQ(0U, specs.size());
    ASSERT_OK(indexer->insertSingleDocumentForInitialSyncOrRecovery(
        operationContext(),
        coll.get(),
        {},
        {},
        /*saveCursorBeforeWrite=*/[]() {},
        /*restoreCursorAfterWrite=*/[]() {}));
    indexer->abortWithoutCleanup(operationContext(), coll.get());
}

TEST_F(MultiIndexBlockTest, PersistResumeStateOnAbortWithoutCleanup) {
    auto indexer = getIndexer();
    const auto buildUUID = UUID::gen();
    indexer->setBuildUUID(buildUUID);

    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);
    CollectionWriter coll(operationContext(), &acq);

    auto storageEngine = operationContext()->getServiceContext()->getStorageEngine();
    auto indexBuildInfo1 =
        IndexBuildInfo(BSON("key" << BSON("a" << 1) << "name"
                                  << "a_1"
                                  << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                       "index-1",
                       *storageEngine);

    auto specs = unittest::assertGet(indexer->init(operationContext(),
                                                   coll,
                                                   {indexBuildInfo1},
                                                   MultiIndexBlock::kNoopOnInitFn,
                                                   MultiIndexBlock::InitMode::SteadyState,
                                                   boost::none));
    EXPECT_EQ(1U, specs.size());

    indexer->setIsResumable(true);
    indexer->abortWithoutCleanup(operationContext(), coll.get());
    auto indexBuildIdent = findPersistedResumeState(
        operationContext(), buildUUID, IndexBuildPhaseEnum::kInitialized, coll->uuid());
    ASSERT_TRUE(indexBuildIdent);

    validateTempTableIdentsOnTeardown({*indexBuildInfo1.sideWritesIdent, *indexBuildIdent});
}

TEST_F(MultiIndexBlockTest, PersistResumeStateOnRequestAndCommit) {
    auto indexer = getIndexer();
    const auto buildUUID = UUID::gen();
    indexer->setBuildUUID(buildUUID);

    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);
    CollectionWriter coll(operationContext(), &acq);

    auto storageEngine = operationContext()->getServiceContext()->getStorageEngine();
    auto indexBuildInfo1 =
        IndexBuildInfo(BSON("key" << BSON("a" << 1) << "name"
                                  << "a_1"
                                  << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                       "index-1",
                       *storageEngine);

    auto specs = unittest::assertGet(indexer->init(operationContext(),
                                                   coll,
                                                   {indexBuildInfo1},
                                                   MultiIndexBlock::kNoopOnInitFn,
                                                   MultiIndexBlock::InitMode::SteadyState,
                                                   boost::none));
    EXPECT_EQ(1U, specs.size());

    indexer->setIsResumable(true);
    indexer->persistResumeState(operationContext(), coll.get());
    auto indexBuildIdent = findPersistedResumeState(
        operationContext(), buildUUID, IndexBuildPhaseEnum::kInitialized, coll->uuid());
    ASSERT_TRUE(indexBuildIdent);

    {
        WriteUnitOfWork wuow(operationContext());
        ASSERT_OK(indexer->commit(operationContext(),
                                  coll.getWritableCollection(operationContext()),
                                  MultiIndexBlock::kNoopOnCreateEachFn,
                                  MultiIndexBlock::kNoopOnCommitFn));
        wuow.commit();
    }

    validateTempTableIdentsOnTeardown({*indexBuildInfo1.sideWritesIdent, *indexBuildIdent},
                                      /*droppable=*/true);
}

TEST_F(MultiIndexBlockTest, PersistResumeStateOnRequestAndOnAbort) {
    auto indexer = getIndexer();
    const auto buildUUID = UUID::gen();
    indexer->setBuildUUID(buildUUID);

    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);
    CollectionWriter coll(operationContext(), &acq);

    auto storageEngine = operationContext()->getServiceContext()->getStorageEngine();
    auto indexBuildInfo1 =
        IndexBuildInfo(BSON("key" << BSON("a" << 1) << "name"
                                  << "a_1"
                                  << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                       "index-1",
                       *storageEngine);

    auto specs = unittest::assertGet(indexer->init(operationContext(),
                                                   coll,
                                                   {indexBuildInfo1},
                                                   MultiIndexBlock::kNoopOnInitFn,
                                                   MultiIndexBlock::InitMode::SteadyState,
                                                   boost::none));
    EXPECT_EQ(1U, specs.size());

    indexer->setIsResumable(true);
    indexer->persistResumeState(operationContext(), coll.get());
    auto indexBuildIdent = findPersistedResumeState(
        operationContext(), buildUUID, IndexBuildPhaseEnum::kInitialized, coll->uuid());
    EXPECT_TRUE(indexBuildIdent);

    indexer->abortWithoutCleanup(operationContext(), coll.get());
    indexBuildIdent = findPersistedResumeState(operationContext(), buildUUID);
    ASSERT_TRUE(indexBuildIdent);

    validateTempTableIdentsOnTeardown({*indexBuildInfo1.sideWritesIdent, *indexBuildIdent});
}

TEST_F(MultiIndexBlockTest, InitWriteConflictException) {
    auto indexer = getIndexer();

    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);
    CollectionWriter coll(operationContext(), &acq);

    auto storageEngine = operationContext()->getServiceContext()->getStorageEngine();
    auto indexBuildInfo =
        IndexBuildInfo(BSON("key" << BSON("a" << 1) << "name"
                                  << "a_1"
                                  << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                       *storageEngine,
                       getNSS().dbName());

    {
        WriteUnitOfWork wuow(operationContext());
        ASSERT_THROWS_CODE(
            indexer->init(
                operationContext(),
                coll,
                {indexBuildInfo},
                [] { throwWriteConflictException("Throw WriteConflictException in 'OnInitFn'."); },
                MultiIndexBlock::InitMode::SteadyState,
                boost::none),
            DBException,
            ErrorCodes::WriteConflict);
    }

    {
        WriteUnitOfWork wuow(operationContext());
        indexBuildInfo.indexIdent = "index-1";
        ASSERT_OK(indexer
                      ->init(operationContext(),
                             coll,
                             {indexBuildInfo},
                             MultiIndexBlock::kNoopOnInitFn,
                             MultiIndexBlock::InitMode::SteadyState,
                             boost::none)
                      .getStatus());
        wuow.commit();
    }

    indexer->abortIndexBuild(operationContext(), coll, MultiIndexBlock::kNoopOnCleanUpFn);
}

TEST_F(MultiIndexBlockTest, InitMultipleSpecs) {
    auto indexer = getIndexer();

    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);
    CollectionWriter coll(operationContext(), &acq);

    auto storageEngine = operationContext()->getServiceContext()->getStorageEngine();
    auto indexBuildInfo1 =
        IndexBuildInfo(BSON("key" << BSON("a" << 1) << "name"
                                  << "a_1"
                                  << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                       "index-1",
                       *storageEngine);
    auto indexBuildInfo2 =
        IndexBuildInfo(BSON("key" << BSON("a" << 1) << "name"
                                  << "a_1"
                                  << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                       "index-2",
                       *storageEngine);

    // Starting multiple index builds that conflicts with each other fails, but not with
    // IndexBuildAlreadyInProgress
    {
        WriteUnitOfWork wuow(operationContext());
        auto status = indexer
                          ->init(operationContext(),
                                 coll,
                                 {indexBuildInfo1, indexBuildInfo2},
                                 MultiIndexBlock::kNoopOnInitFn,
                                 MultiIndexBlock::InitMode::SteadyState,
                                 boost::none)
                          .getStatus();
        ASSERT_NOT_OK(status);
        EXPECT_NE(status, ErrorCodes::IndexBuildAlreadyInProgress);
    }

    // Start one index build is OK
    {
        WriteUnitOfWork wuow(operationContext());
        ASSERT_OK(indexer
                      ->init(operationContext(),
                             coll,
                             {indexBuildInfo1},
                             MultiIndexBlock::kNoopOnInitFn,
                             MultiIndexBlock::InitMode::SteadyState,
                             boost::none)
                      .getStatus());
        wuow.commit();
    }

    auto secondaryIndexer = std::make_unique<MultiIndexBlock>();

    // Trying to start the index build again fails with IndexBuildAlreadyInProgress
    {
        WriteUnitOfWork wuow(operationContext());
        EXPECT_EQ(secondaryIndexer
                      ->init(operationContext(),
                             coll,
                             {indexBuildInfo1},
                             MultiIndexBlock::kNoopOnInitFn,
                             MultiIndexBlock::InitMode::SteadyState,
                             boost::none)
                      .getStatus(),
                  ErrorCodes::IndexBuildAlreadyInProgress);
    }

    // Trying to start multiple index builds with the same spec fails with
    // IndexBuildAlreadyInProgress if there is an existing index build matching any spec
    {
        WriteUnitOfWork wuow(operationContext());
        EXPECT_EQ(secondaryIndexer
                      ->init(operationContext(),
                             coll,
                             {indexBuildInfo1, indexBuildInfo2},
                             MultiIndexBlock::kNoopOnInitFn,
                             MultiIndexBlock::InitMode::SteadyState,
                             boost::none)
                      .getStatus(),
                  ErrorCodes::IndexBuildAlreadyInProgress);
    }

    auto indexBuildInfo3 =
        IndexBuildInfo(BSON("key" << BSON("b" << 1) << "name"
                                  << "b_1"
                                  << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                       "index-2",
                       *storageEngine);

    // If one of the requested specs are already in progress we fail with
    // IndexBuildAlreadyInProgress
    {
        WriteUnitOfWork wuow(operationContext());
        EXPECT_EQ(secondaryIndexer
                      ->init(operationContext(),
                             coll,
                             {indexBuildInfo3, indexBuildInfo1},
                             MultiIndexBlock::kNoopOnInitFn,
                             MultiIndexBlock::InitMode::SteadyState,
                             boost::none)
                      .getStatus(),
                  ErrorCodes::IndexBuildAlreadyInProgress);
    }

    indexer->abortIndexBuild(operationContext(), coll, MultiIndexBlock::kNoopOnCleanUpFn);
}

TEST_F(MultiIndexBlockTest, CaptureInitialDrainTailsForAllIndexes) {
    auto* indexer = getIndexer();
    auto* opCtx = operationContext();
    auto acq = acquireCollection(
        opCtx,
        CollectionAcquisitionRequest::fromOpCtx(opCtx, getNSS(), AcquisitionPrerequisites::kWrite),
        MODE_X);
    CollectionWriter coll{opCtx, &acq};
    auto* storageEngine = opCtx->getServiceContext()->getStorageEngine();
    std::vector<IndexBuildInfo> infos{
        IndexBuildInfo(BSON("v" << 2 << "name" << "a_1" << "key" << BSON("a" << 1)),
                       "index-1",
                       *storageEngine),
        IndexBuildInfo(BSON("v" << 2 << "name" << "b_1" << "key" << BSON("b" << 1)),
                       "index-2",
                       *storageEngine)};
    ASSERT_OK(indexer
                  ->init(opCtx,
                         coll,
                         infos,
                         MultiIndexBlock::kNoopOnInitFn,
                         MultiIndexBlock::InitMode::SteadyState,
                         boost::none)
                  .getStatus());
    ON_BLOCK_EXIT(
        [&] { indexer->abortIndexBuild(opCtx, coll, MultiIndexBlock::kNoopOnCleanUpFn); });
    auto getInterceptor = [&](const char* name) {
        auto* entry = coll->getIndexCatalog()->findIndexByName(
            opCtx, name, IndexCatalog::InclusionPolicy::kAll);
        ASSERT(entry);
        auto interceptor = entry->indexBuildInterceptor();
        ASSERT(interceptor);
        return interceptor;
    };
    auto first = getInterceptor("a_1");
    auto second = getInterceptor("b_1");
    {
        WriteUnitOfWork wuow{opCtx};
        first->createDeferredTables(opCtx);
        second->createDeferredTables(opCtx);
        wuow.commit();
    }
    auto& ru = *shard_role_details::getRecoveryUnit(opCtx);
    auto firstTable = storageEngine->getEngine()->getInternalRecordStore(
        ru, *infos[0].sideWritesIdent, KeyFormat::Long);
    auto secondTable = storageEngine->getEngine()->getInternalRecordStore(
        ru, *infos[1].sideWritesIdent, KeyFormat::Long);

    auto doc = BSON("value" << 1);
    auto insert = [&](RecordStore& table) {
        WriteUnitOfWork wuow{opCtx};
        const auto id = unittest::assertGet(
            table.insertRecord(opCtx, ru, doc.objdata(), doc.objsize(), Timestamp()));
        wuow.commit();
        return id;
    };
    // The first index starts empty while the second already side writes.
    auto originalSecond = insert(*secondTable);
    indexer->captureInitialDrainTails(opCtx, coll.get());

    auto laterFirst = insert(*firstTable);
    auto laterSecond = insert(*secondTable);
    indexer->captureInitialDrainTails(opCtx, coll.get());

    EXPECT_TRUE(first->captureInitialDrainTail(opCtx).isNull());
    EXPECT_EQ(second->captureInitialDrainTail(opCtx), originalSecond);
    EXPECT_EQ(firstTable->getLargestKey(opCtx, ru), laterFirst);
    EXPECT_EQ(secondTable->getLargestKey(opCtx, ru), laterSecond);
    EXPECT_GT(laterSecond, originalSecond);
}

TEST_F(MultiIndexBlockTest, AddDocumentBetweenInitAndInsertAll) {
    auto indexer = getIndexer();

    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);

    auto storageEngine = operationContext()->getServiceContext()->getStorageEngine();
    auto indexBuildInfo =
        IndexBuildInfo(BSON("key" << BSON("a" << 1) << "name"
                                  << "a_1"
                                  << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                       "index-1",
                       *storageEngine);

    {
        CollectionWriter coll(operationContext(), &acq);
        WriteUnitOfWork wuow(operationContext());
        ASSERT_OK(indexer
                      ->init(operationContext(),
                             coll,
                             {indexBuildInfo},
                             MultiIndexBlock::kNoopOnInitFn,
                             MultiIndexBlock::InitMode::SteadyState,
                             boost::none)
                      .getStatus());
        wuow.commit();
    }

    {
        WriteUnitOfWork wuow(operationContext());
        ASSERT_OK(Helpers::insert(
            operationContext(), acq.getCollectionPtr(), BSON("_id" << 0 << "a" << 1)));
        wuow.commit();
    }

    ASSERT_OK(indexer->insertAllDocumentsInCollection(operationContext(), getNSS()));
    ASSERT_OK(indexer->drainBackgroundWrites(operationContext(),
                                             RecoveryUnit::ReadSource::kNoTimestamp,
                                             IndexBuildInterceptor::DrainYieldPolicy::kNoYield,
                                             IndexBuildInterceptor::DrainPhase::kFinal));

    {
        CollectionWriter coll(operationContext(), &acq);
        WriteUnitOfWork wuow(operationContext());
        ASSERT_OK(indexer->commit(operationContext(),
                                  coll.getWritableCollection(operationContext()),
                                  MultiIndexBlock::kNoopOnCreateEachFn,
                                  MultiIndexBlock::kNoopOnCommitFn));
        wuow.commit();
    }
}

TEST_F(MultiIndexBlockTest, DrainBackgroundWritesYieldIsTracked) {
    otel::metrics::OtelMetricsCapturer capturer;
    int64_t drainYieldsBefore = 0;
    if (capturer.canReadMetrics()) {
        drainYieldsBefore =
            capturer.readInt64Counter(otel::metrics::MetricNames::kIndexBuildSideWritesDrainYields);
    }

    auto indexer = getIndexer();
    auto storageEngine = operationContext()->getServiceContext()->getStorageEngine();
    auto indexBuildInfo =
        IndexBuildInfo(BSON("key" << BSON("a" << 1) << "name"
                                  << "a_1"
                                  << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                       "index-1",
                       *storageEngine);

    {
        auto acq =
            acquireCollection(operationContext(),
                              CollectionAcquisitionRequest::fromOpCtx(
                                  operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                              MODE_X);

        {
            CollectionWriter coll(operationContext(), &acq);
            WriteUnitOfWork wuow(operationContext());
            ASSERT_OK(indexer
                          ->init(operationContext(),
                                 coll,
                                 {indexBuildInfo},
                                 MultiIndexBlock::kNoopOnInitFn,
                                 MultiIndexBlock::InitMode::SteadyState,
                                 boost::none)
                          .getStatus());
            wuow.commit();
        }

        {
            WriteUnitOfWork wuow(operationContext());
            ASSERT_OK(Helpers::insert(
                operationContext(), acq.getCollectionPtr(), BSON("_id" << 0 << "a" << 1)));
            wuow.commit();
        }

        ASSERT_OK(indexer->insertAllDocumentsInCollection(operationContext(), getNSS()));
    }

    {
        auto acq =
            acquireCollection(operationContext(),
                              CollectionAcquisitionRequest::fromOpCtx(
                                  operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                              MODE_IX);
        ASSERT_OK(
            indexer->drainBackgroundWrites(operationContext(),
                                           RecoveryUnit::ReadSource::kNoTimestamp,
                                           IndexBuildInterceptor::DrainYieldPolicy::kYield,
                                           IndexBuildInterceptor::DrainPhase::kBeforeReadiness));
    }

    if (capturer.canReadMetrics()) {
        EXPECT_EQ(
            capturer.readInt64Counter(otel::metrics::MetricNames::kIndexBuildSideWritesDrainYields),
            drainYieldsBefore + 1);
    }

    {
        auto acq =
            acquireCollection(operationContext(),
                              CollectionAcquisitionRequest::fromOpCtx(
                                  operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                              MODE_X);
        CollectionWriter coll(operationContext(), &acq);
        WriteUnitOfWork wuow(operationContext());
        ASSERT_OK(indexer->commit(operationContext(),
                                  coll.getWritableCollection(operationContext()),
                                  MultiIndexBlock::kNoopOnCreateEachFn,
                                  MultiIndexBlock::kNoopOnCommitFn));
        wuow.commit();
    }
}

TEST_F(MultiIndexBlockTest, CommitUsesCommitTimestampForTemporaryTableDrops) {
    auto indexer = getIndexer();
    const auto buildUUID = UUID::gen();
    indexer->setBuildUUID(buildUUID);

    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);
    CollectionWriter coll(operationContext(), &acq);

    auto storageEngine = operationContext()->getServiceContext()->getStorageEngine();
    auto indexBuildInfo =
        IndexBuildInfo(BSON("key" << BSON("a" << 1) << "name"
                                  << "a_1"
                                  << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                       "index-1",
                       *storageEngine);

    auto specs = unittest::assertGet(indexer->init(operationContext(),
                                                   coll,
                                                   {indexBuildInfo},
                                                   MultiIndexBlock::kNoopOnInitFn,
                                                   MultiIndexBlock::InitMode::SteadyState,
                                                   boost::none));
    EXPECT_EQ(1U, specs.size());

    auto sideWritesIdent = *indexBuildInfo.sideWritesIdent;
    EXPECT_TRUE(storageEngine->getEngine()->hasIdent(
        *shard_role_details::getRecoveryUnit(operationContext()), sideWritesIdent));

    const Timestamp commitTs(100, 0);
    shard_role_details::getRecoveryUnit(operationContext())->setCommitTimestamp(commitTs);

    {
        WriteUnitOfWork wuow(operationContext());
        ASSERT_OK(indexer->commit(operationContext(),
                                  coll.getWritableCollection(operationContext()),
                                  MultiIndexBlock::kNoopOnCreateEachFn,
                                  MultiIndexBlock::kNoopOnCommitFn));
        wuow.commit();
    }

    // After commit, the ident is still in WiredTiger but is drop-pending in the reaper.
    EXPECT_TRUE(storageEngine->getEngine()->hasIdent(
        *shard_role_details::getRecoveryUnit(operationContext()), sideWritesIdent));

    // The drop was registered at the commit timestamp. A timestamp <= commitTs should fail.
    ASSERT_THROWS_CODE(
        storageEngine->dropIdentTimestamped(operationContext(), sideWritesIdent, commitTs),
        DBException,
        ErrorCodes::ObjectIsBusy);

    // A timestamp greater than commitTs should succeed.
    storageEngine->dropIdentTimestamped(
        operationContext(), sideWritesIdent, Timestamp(commitTs.getSecs() + 1, 0));
    EXPECT_FALSE(storageEngine->getEngine()->hasIdent(
        *shard_role_details::getRecoveryUnit(operationContext()), sideWritesIdent));
}

TEST_F(MultiIndexBlockTest, CommitWithNoCommitTimestampDropsImmediately) {
    auto indexer = getIndexer();
    const auto buildUUID = UUID::gen();
    indexer->setBuildUUID(buildUUID);

    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);
    CollectionWriter coll(operationContext(), &acq);

    auto storageEngine = operationContext()->getServiceContext()->getStorageEngine();
    auto indexBuildInfo =
        IndexBuildInfo(BSON("key" << BSON("a" << 1) << "name"
                                  << "a_1"
                                  << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                       "index-1",
                       *storageEngine);

    auto specs = unittest::assertGet(indexer->init(operationContext(),
                                                   coll,
                                                   {indexBuildInfo},
                                                   MultiIndexBlock::kNoopOnInitFn,
                                                   MultiIndexBlock::InitMode::SteadyState,
                                                   boost::none));
    EXPECT_EQ(1U, specs.size());

    auto sideWritesIdent = *indexBuildInfo.sideWritesIdent;
    EXPECT_TRUE(storageEngine->getEngine()->hasIdent(
        *shard_role_details::getRecoveryUnit(operationContext()), sideWritesIdent));

    {
        WriteUnitOfWork wuow(operationContext());
        ASSERT_OK(indexer->commit(operationContext(),
                                  coll.getWritableCollection(operationContext()),
                                  MultiIndexBlock::kNoopOnCreateEachFn,
                                  MultiIndexBlock::kNoopOnCommitFn));
        wuow.commit();
    }

    // The ident is still in WiredTiger, pending drop in the reaper.
    EXPECT_TRUE(storageEngine->getEngine()->hasIdent(
        *shard_role_details::getRecoveryUnit(operationContext()), sideWritesIdent));

    // Without a commit timestamp, the drop is registered as Immediate.
    ASSERT_OK(storageEngine->immediatelyCompletePendingDrop(operationContext(), sideWritesIdent));
    EXPECT_FALSE(storageEngine->getEngine()->hasIdent(
        *shard_role_details::getRecoveryUnit(operationContext()), sideWritesIdent));
}

TEST_F(MultiIndexBlockTest, AbortDropsTemporaryTables) {
    auto indexer = getIndexer();

    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);
    CollectionWriter coll(operationContext(), &acq);

    auto storageEngine = operationContext()->getServiceContext()->getStorageEngine();
    auto indexBuildInfo =
        IndexBuildInfo(BSON("key" << BSON("a" << 1) << "name"
                                  << "a_1"
                                  << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                       "index-1",
                       *storageEngine);

    auto specs = unittest::assertGet(indexer->init(operationContext(),
                                                   coll,
                                                   {indexBuildInfo},
                                                   MultiIndexBlock::kNoopOnInitFn,
                                                   MultiIndexBlock::InitMode::SteadyState,
                                                   boost::none));
    EXPECT_EQ(1U, specs.size());

    auto sideWritesIdent = *indexBuildInfo.sideWritesIdent;
    EXPECT_TRUE(storageEngine->getEngine()->hasIdent(
        *shard_role_details::getRecoveryUnit(operationContext()), sideWritesIdent));

    indexer->abortIndexBuild(operationContext(), coll, MultiIndexBlock::kNoopOnCleanUpFn);

    // After abort, the ident is still in WiredTiger but is drop-pending in the reaper.
    EXPECT_TRUE(storageEngine->getEngine()->hasIdent(
        *shard_role_details::getRecoveryUnit(operationContext()), sideWritesIdent));
    ASSERT_OK(storageEngine->immediatelyCompletePendingDrop(operationContext(), sideWritesIdent));
    EXPECT_FALSE(storageEngine->getEngine()->hasIdent(
        *shard_role_details::getRecoveryUnit(operationContext()), sideWritesIdent));
}

// With resumable primary-driven index builds enabled, MultiIndexBlock::init must create the
// per-build internal WT table whose ident matches ident::generateNewIndexBuildIdent(buildUUID),
// and MultiIndexBlock::commit must drop it.
TEST_F(MultiIndexBlockTest, CommitDropsResumablePrimaryDrivenIndexBuildTable) {
    unittest::ServerParameterGuard pdibEnabled{"featureFlagPrimaryDrivenIndexBuilds", true};
    unittest::ServerParameterGuard resumableEnabled{"featureFlagResumablePrimaryDrivenIndexBuilds",
                                                    true};

    auto indexer = getIndexer();
    const auto buildUUID = UUID::gen();
    indexer->setBuildUUID(buildUUID);
    indexer->setContainerWriteBehavior(ContainerWriteBehavior::kReplicate);
    indexer->setIsResumable(true);

    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);
    CollectionWriter coll(operationContext(), &acq);

    auto storageEngine = operationContext()->getServiceContext()->getStorageEngine();
    auto indexBuildInfo =
        IndexBuildInfo(BSON("key" << BSON("a" << 1) << "name"
                                  << "a_1"
                                  << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                       "index-1",
                       *storageEngine);

    auto specs = unittest::assertGet(indexer->init(operationContext(),
                                                   coll,
                                                   {indexBuildInfo},
                                                   MultiIndexBlock::kNoopOnInitFn,
                                                   MultiIndexBlock::InitMode::SteadyState,
                                                   boost::none));
    EXPECT_EQ(1U, specs.size());

    const auto indexBuildIdent = ident::generateNewIndexBuildIdent(buildUUID);
    EXPECT_TRUE(storageEngine->getEngine()->hasIdent(
        *shard_role_details::getRecoveryUnit(operationContext()), indexBuildIdent));

    {
        WriteUnitOfWork wuow(operationContext());
        ASSERT_OK(indexer->commit(operationContext(),
                                  coll.getWritableCollection(operationContext()),
                                  MultiIndexBlock::kNoopOnCreateEachFn,
                                  MultiIndexBlock::kNoopOnCommitFn));
        wuow.commit();
    }

    // After commit the ident is drop-pending; immediatelyCompletePendingDrop finalizes it.
    ASSERT_OK(storageEngine->immediatelyCompletePendingDrop(operationContext(), indexBuildIdent));
    EXPECT_FALSE(storageEngine->getEngine()->hasIdent(
        *shard_role_details::getRecoveryUnit(operationContext()), indexBuildIdent));
}

// When the build is not resumable, MultiIndexBlock::init must NOT eagerly create the per-build
// internal index build table — even if the container-write behavior is kReplicate.
TEST_F(MultiIndexBlockTest, InitSkipsResumablePrimaryDrivenIndexBuildTableWhenNotResumable) {
    unittest::ServerParameterGuard pdibEnabled{"featureFlagPrimaryDrivenIndexBuilds", true};

    auto indexer = getIndexer();
    const auto buildUUID = UUID::gen();
    indexer->setBuildUUID(buildUUID);
    indexer->setContainerWriteBehavior(ContainerWriteBehavior::kReplicate);
    // Intentionally leave _isResumable at its default (false).

    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);
    CollectionWriter coll(operationContext(), &acq);

    auto storageEngine = operationContext()->getServiceContext()->getStorageEngine();
    auto indexBuildInfo =
        IndexBuildInfo(BSON("key" << BSON("a" << 1) << "name"
                                  << "a_1"
                                  << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                       "index-1",
                       *storageEngine);

    auto specs = unittest::assertGet(indexer->init(operationContext(),
                                                   coll,
                                                   {indexBuildInfo},
                                                   MultiIndexBlock::kNoopOnInitFn,
                                                   MultiIndexBlock::InitMode::SteadyState,
                                                   boost::none));
    EXPECT_EQ(1U, specs.size());

    const auto indexBuildIdent = ident::generateNewIndexBuildIdent(buildUUID);
    EXPECT_FALSE(storageEngine->getEngine()->hasIdent(
        *shard_role_details::getRecoveryUnit(operationContext()), indexBuildIdent));

    indexer->abortIndexBuild(operationContext(), coll, MultiIndexBlock::kNoopOnCleanUpFn);
}

// With resumable primary-driven index builds enabled, MultiIndexBlock::init must create the
// per-build internal WT table whose ident matches ident::generateNewIndexBuildIdent(buildUUID),
// and MultiIndexBlock::abort must drop it.
TEST_F(MultiIndexBlockTest, AbortDropsResumablePrimaryDrivenIndexBuildTable) {
    unittest::ServerParameterGuard pdibEnabled{"featureFlagPrimaryDrivenIndexBuilds", true};
    unittest::ServerParameterGuard resumableEnabled{"featureFlagResumablePrimaryDrivenIndexBuilds",
                                                    true};

    auto indexer = getIndexer();
    const auto buildUUID = UUID::gen();
    indexer->setBuildUUID(buildUUID);
    indexer->setContainerWriteBehavior(ContainerWriteBehavior::kReplicate);
    indexer->setIsResumable(true);

    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);
    CollectionWriter coll(operationContext(), &acq);

    auto storageEngine = operationContext()->getServiceContext()->getStorageEngine();
    auto indexBuildInfo =
        IndexBuildInfo(BSON("key" << BSON("a" << 1) << "name"
                                  << "a_1"
                                  << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                       "index-1",
                       *storageEngine);

    auto specs = unittest::assertGet(indexer->init(operationContext(),
                                                   coll,
                                                   {indexBuildInfo},
                                                   MultiIndexBlock::kNoopOnInitFn,
                                                   MultiIndexBlock::InitMode::SteadyState,
                                                   boost::none));
    EXPECT_EQ(1U, specs.size());

    const auto indexBuildIdent = ident::generateNewIndexBuildIdent(buildUUID);
    EXPECT_TRUE(storageEngine->getEngine()->hasIdent(
        *shard_role_details::getRecoveryUnit(operationContext()), indexBuildIdent));

    indexer->abortIndexBuild(operationContext(), coll, MultiIndexBlock::kNoopOnCleanUpFn);

    ASSERT_OK(storageEngine->immediatelyCompletePendingDrop(operationContext(), indexBuildIdent));
    EXPECT_FALSE(storageEngine->getEngine()->hasIdent(
        *shard_role_details::getRecoveryUnit(operationContext()), indexBuildIdent));
}

TEST_F(MultiIndexBlockTest, InitFailureAfterResumableTableCreationDropsResumeTable) {
    unittest::ServerParameterGuard pdibEnabled{"featureFlagPrimaryDrivenIndexBuilds", true};
    unittest::ServerParameterGuard resumableEnabled{"featureFlagResumablePrimaryDrivenIndexBuilds",
                                                    true};

    auto indexer = getIndexer();
    const auto buildUUID = UUID::gen();
    indexer->setBuildUUID(buildUUID);
    indexer->setContainerWriteBehavior(ContainerWriteBehavior::kReplicate);
    indexer->setIsResumable(true);

    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);
    CollectionWriter coll(operationContext(), &acq);

    auto storageEngine = operationContext()->getServiceContext()->getStorageEngine();
    auto spec = BSON("key" << BSON("a" << 1) << "name"
                           << "a_1"
                           << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion));
    // Requesting the same spec twice fails the second index build block, which runs after the
    // internal index build table has been created.
    IndexBuildInfo indexBuildInfo(spec, "index-1", *storageEngine);
    IndexBuildInfo duplicateIndexBuildInfo(spec, "index-2", *storageEngine);

    // This ident is what init() generates internally for the resume table
    auto resumeTableIdent = ident::generateNewIndexBuildIdent(buildUUID);

    ASSERT_NOT_OK(indexer
                      ->init(operationContext(),
                             coll,
                             {indexBuildInfo, duplicateIndexBuildInfo},
                             MultiIndexBlock::kNoopOnInitFn,
                             MultiIndexBlock::InitMode::SteadyState,
                             boost::none)
                      .getStatus());

    // The resume table should have been created
    EXPECT_TRUE(storageEngine->getEngine()->hasIdent(
        *shard_role_details::getRecoveryUnit(operationContext()), resumeTableIdent));

    // immediatelyCompletePendingDrop() returns OK even if the ident isn't drop-pending, but if it
    // wasn't drop-pending the ident would still exist afterwards.
    ASSERT_OK(storageEngine->immediatelyCompletePendingDrop(operationContext(), resumeTableIdent));
    EXPECT_FALSE(storageEngine->getEngine()->hasIdent(
        *shard_role_details::getRecoveryUnit(operationContext()), resumeTableIdent));
}

TEST_F(MultiIndexBlockTest, ResumablePrimaryDrivenIndexBuildTableIsCreatedAfterOnInit) {
    unittest::ServerParameterGuard pdibEnabled{"featureFlagPrimaryDrivenIndexBuilds", true};
    unittest::ServerParameterGuard resumableEnabled{"featureFlagResumablePrimaryDrivenIndexBuilds",
                                                    true};

    auto indexer = getIndexer();
    auto buildUUID = UUID::gen();
    indexer->setBuildUUID(buildUUID);
    indexer->setContainerWriteBehavior(ContainerWriteBehavior::kReplicate);
    indexer->setIsResumable(true);

    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);
    CollectionWriter coll{operationContext(), &acq};

    auto storageEngine = operationContext()->getServiceContext()->getStorageEngine();
    auto indexBuildInfo =
        IndexBuildInfo(BSON("key" << BSON("a" << 1) << "name"
                                  << "a_1"
                                  << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                       "index-1",
                       *storageEngine);

    auto indexBuildIdent = ident::generateNewIndexBuildIdent(buildUUID);

    bool onInitRan = false;
    auto specs = unittest::assertGet(indexer->init(
        operationContext(),
        coll,
        {indexBuildInfo},
        [&] {
            onInitRan = true;
            EXPECT_FALSE(storageEngine->getEngine()->hasIdent(
                *shard_role_details::getRecoveryUnit(operationContext()), indexBuildIdent));
        },
        MultiIndexBlock::InitMode::SteadyState,
        boost::none));
    EXPECT_EQ(specs.size(), 1);
    EXPECT_TRUE(onInitRan);

    EXPECT_TRUE(storageEngine->getEngine()->hasIdent(
        *shard_role_details::getRecoveryUnit(operationContext()), indexBuildIdent));

    indexer->abortIndexBuild(operationContext(), coll, MultiIndexBlock::kNoopOnCleanUpFn);
}

TEST_F(MultiIndexBlockTest, PdibPersistsMultikeyStateRecoveredWhileDraining) {
    unittest::ServerParameterGuard containerWritesEnabled{"featureFlagContainerWrites", true};
    unittest::ServerParameterGuard pdibEnabled{"featureFlagPrimaryDrivenIndexBuilds", true};
    unittest::ServerParameterGuard resumableEnabled{"featureFlagResumablePrimaryDrivenIndexBuilds",
                                                    true};

    static_cast<repl::ReplicationCoordinatorMock*>(
        repl::ReplicationCoordinator::get(getServiceContext()))
        ->alwaysAllowWrites(true);

    auto indexer = getIndexer();
    auto buildUUID = UUID::gen();
    indexer->setBuildUUID(buildUUID);
    indexer->setIndexBuildMethod(IndexBuildMethodEnum::kPrimaryDriven);
    indexer->setContainerWriteBehavior(ContainerWriteBehavior::kReplicate);
    indexer->setIsResumable(true);

    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);
    CollectionWriter coll{operationContext(), &acq};

    auto storageEngine = operationContext()->getServiceContext()->getStorageEngine();
    auto indexBuildInfo =
        IndexBuildInfo{BSON("key" << BSON("a" << 1) << "name"
                                  << "a_1"
                                  << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                       "index-1",
                       *storageEngine};

    ASSERT_OK(indexer
                  ->init(operationContext(),
                         coll,
                         {indexBuildInfo},
                         MultiIndexBlock::kNoopOnInitFn,
                         MultiIndexBlock::InitMode::SteadyState,
                         boost::none)
                  .getStatus());

    {
        WriteUnitOfWork wuow{operationContext()};
        ASSERT_OK(Helpers::insert(operationContext(), coll.get(), BSON("_id" << 0 << "a" << 1)));
        wuow.commit();
    }
    ASSERT_OK(indexer->insertAllDocumentsInCollection(operationContext(), getNSS()));

    // Nothing the collection scan saw was multikey.
    shard_role_details::getRecoveryUnit(operationContext())->abandonSnapshot();
    {
        auto beforeInfo = index_builds::readAndParseResumeIndexInfo(
            storageEngine, operationContext(), ident::generateNewIndexBuildIdent(buildUUID));
        ASSERT_TRUE(beforeInfo);
        ASSERT_EQ(beforeInfo->getIndexes().size(), 1);
        EXPECT_FALSE(beforeInfo->getIndexes()[0].getIsMultikey());
    }

    // A concurrent write that makes the index multikey, recorded as a side write.
    auto* entry = coll->getIndexCatalog()->findIndexByName(
        operationContext(), "a_1", IndexCatalog::InclusionPolicy::kAll);
    ASSERT(entry);
    auto interceptor = entry->indexBuildInterceptor();
    ASSERT(interceptor);

    key_string::HeapBuilder ksBuilder{key_string::Version::kLatestVersion};
    ksBuilder.appendNumberLong(10);
    ksBuilder.appendRecordId(RecordId{2});
    key_string::Value keyString{ksBuilder.release()};
    MultikeyPaths multikeyPaths{MultikeyComponents{0}};
    {
        WriteUnitOfWork wuow(operationContext());
        int64_t numKeys = 0;
        ASSERT_OK(interceptor->sideWrite(operationContext(),
                                         coll.get(),
                                         entry,
                                         {keyString},
                                         {},
                                         multikeyPaths,
                                         /*isMultikey=*/true,
                                         IndexBuildInterceptor::Op::kInsert,
                                         &numKeys));
        wuow.commit();
    }

    ASSERT_OK(indexer->drainBackgroundWrites(operationContext(),
                                             RecoveryUnit::ReadSource::kNoTimestamp,
                                             IndexBuildInterceptor::DrainYieldPolicy::kNoYield,
                                             IndexBuildInterceptor::DrainPhase::kFinal));

    // The drained state is now in the resume record, not only in this node's memory.
    shard_role_details::getRecoveryUnit(operationContext())->abandonSnapshot();
    auto resumeInfo = index_builds::readAndParseResumeIndexInfo(
        storageEngine, operationContext(), ident::generateNewIndexBuildIdent(buildUUID));
    ASSERT_TRUE(resumeInfo);
    ASSERT_EQ(resumeInfo->getIndexes().size(), 1);
    EXPECT_TRUE(resumeInfo->getIndexes()[0].getIsMultikey());
    EXPECT_FALSE(resumeInfo->getIndexes()[0].getMultikeyPaths().empty());

    indexer->abortIndexBuild(operationContext(), coll, MultiIndexBlock::kNoopOnCleanUpFn);
}

TEST_F(MultiIndexBlockTest, PdibPersistsMultikeyStateRecoveredWhileRetryingSkippedRecords) {
    unittest::ServerParameterGuard containerWritesEnabled{"featureFlagContainerWrites", true};
    unittest::ServerParameterGuard pdibEnabled{"featureFlagPrimaryDrivenIndexBuilds", true};
    unittest::ServerParameterGuard resumableEnabled{"featureFlagResumablePrimaryDrivenIndexBuilds",
                                                    true};

    static_cast<repl::ReplicationCoordinatorMock*>(
        repl::ReplicationCoordinator::get(getServiceContext()))
        ->alwaysAllowWrites(true);

    auto indexer = getIndexer();
    auto buildUUID = UUID::gen();
    indexer->setBuildUUID(buildUUID);
    indexer->setIndexBuildMethod(IndexBuildMethodEnum::kPrimaryDriven);
    indexer->setContainerWriteBehavior(ContainerWriteBehavior::kReplicate);
    indexer->setIsResumable(true);

    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);
    CollectionWriter coll{operationContext(), &acq};

    auto storageEngine = operationContext()->getServiceContext()->getStorageEngine();
    auto indexBuildInfo =
        IndexBuildInfo(BSON("key" << BSON("a.b" << 1) << "name"
                                  << "a.b_1"
                                  << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                       "index-1",
                       *storageEngine);

    ASSERT_OK(indexer
                  ->init(operationContext(),
                         coll,
                         {indexBuildInfo},
                         MultiIndexBlock::kNoopOnInitFn,
                         MultiIndexBlock::InitMode::SteadyState,
                         boost::none)
                  .getStatus());

    // Scanned: the array sits at "a.b", the second path component.
    {
        WriteUnitOfWork wuow{operationContext()};
        ASSERT_OK(Helpers::insert(operationContext(),
                                  coll.get(),
                                  BSON("_id" << 0 << "a" << BSON("b" << BSON_ARRAY(1 << 2)))));
        wuow.commit();
    }
    ASSERT_OK(indexer->insertAllDocumentsInCollection(operationContext(), getNSS()));
    ASSERT_OK(indexer->drainBackgroundWrites(operationContext(),
                                             RecoveryUnit::ReadSource::kNoTimestamp,
                                             IndexBuildInterceptor::DrainYieldPolicy::kNoYield,
                                             IndexBuildInterceptor::DrainPhase::kFinal));

    const auto multikeyComponents = [&]() -> std::vector<int32_t> {
        shard_role_details::getRecoveryUnit(operationContext())->abandonSnapshot();
        auto resumeInfo = index_builds::readAndParseResumeIndexInfo(
            storageEngine, operationContext(), ident::generateNewIndexBuildIdent(buildUUID));
        ASSERT_TRUE(resumeInfo);
        ASSERT_EQ(resumeInfo->getIndexes().size(), 1);
        auto& paths = resumeInfo->getIndexes()[0].getMultikeyPaths();
        ASSERT_EQ(paths.size(), 1);
        return paths[0].getMultikeyComponents();
    };

    // Only the second component so far, from the document the scan saw.
    EXPECT_EQ(std::vector<int32_t>{1}, multikeyComponents());

    // A document whose array sits at "a" instead, written after the scan and left undrained, so
    // that the retry below is the only thing that can report its paths.
    {
        WriteUnitOfWork wuow(operationContext());
        ASSERT_OK(Helpers::insert(
            operationContext(), coll.get(), BSON("_id" << 1 << "a" << BSON_ARRAY(BSON("b" << 9)))));
        wuow.commit();
    }

    auto* entry = coll->getIndexCatalog()->findIndexByName(
        operationContext(), "a.b_1", IndexCatalog::InclusionPolicy::kAll);
    ASSERT(entry);
    auto interceptor = entry->indexBuildInterceptor();
    ASSERT(interceptor);
    {
        WriteUnitOfWork wuow{operationContext()};
        interceptor->getSkippedRecordTracker().record(operationContext(), coll.get(), RecordId{2});
        wuow.commit();
    }

    ASSERT_OK(indexer->retrySkippedRecords(operationContext(), coll.get()));

    // The retry found the first component multikey, and that reached the resume record.
    EXPECT_EQ((std::vector<int32_t>{0, 1}), multikeyComponents());

    indexer->abortIndexBuild(operationContext(), coll, MultiIndexBlock::kNoopOnCleanUpFn);
}

// With resumable PDIB enabled, the first call to drainBackgroundWrites must
// transition into kDrainWrites and persist a ResumeIndexInfo with that phase to the replicated
// internal-indexBuild-<UUID> table.
TEST_F(MultiIndexBlockTest, PdibPersistsResumeStateOnFirstDrain) {
    unittest::ServerParameterGuard containerWritesEnabled{"featureFlagContainerWrites", true};
    unittest::ServerParameterGuard pdibEnabled{"featureFlagPrimaryDrivenIndexBuilds", true};
    unittest::ServerParameterGuard resumableEnabled{"featureFlagResumablePrimaryDrivenIndexBuilds",
                                                    true};

    // Container writes refuse if we're not the primary; the fixture's mock returns false from
    // canAcceptWritesFor by default, so allow writes explicitly.
    static_cast<repl::ReplicationCoordinatorMock*>(
        repl::ReplicationCoordinator::get(getServiceContext()))
        ->alwaysAllowWrites(true);

    auto indexer = getIndexer();
    const auto buildUUID = UUID::gen();
    indexer->setBuildUUID(buildUUID);
    indexer->setIndexBuildMethod(IndexBuildMethodEnum::kPrimaryDriven);
    indexer->setContainerWriteBehavior(ContainerWriteBehavior::kReplicate);
    indexer->setIsResumable(true);

    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);
    CollectionWriter coll(operationContext(), &acq);

    auto storageEngine = operationContext()->getServiceContext()->getStorageEngine();
    auto indexBuildInfo =
        IndexBuildInfo(BSON("key" << BSON("a" << 1) << "name"
                                  << "a_1"
                                  << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                       "index-1",
                       *storageEngine);

    auto specs = unittest::assertGet(indexer->init(operationContext(),
                                                   coll,
                                                   {indexBuildInfo},
                                                   MultiIndexBlock::kNoopOnInitFn,
                                                   MultiIndexBlock::InitMode::SteadyState,
                                                   boost::none));
    EXPECT_EQ(1U, specs.size());

    // Insert one document so insertAllDocumentsInCollection runs the collection scan and
    // creates the bulk loader for the kReplicate path.
    {
        WriteUnitOfWork wuow(operationContext());
        ASSERT_OK(Helpers::insert(operationContext(), coll.get(), BSON("_id" << 0 << "a" << 1)));
        wuow.commit();
    }

    // Before any drain, the table exists but no resume record has been written yet.
    {
        auto indexBuildIdent = ident::generateNewIndexBuildIdent(buildUUID);
        if (storageEngine->getEngine()->hasIdent(
                *shard_role_details::getRecoveryUnit(operationContext()), indexBuildIdent)) {
            shard_role_details::getRecoveryUnit(operationContext())->abandonSnapshot();
            EXPECT_FALSE(index_builds::readAndParseResumeIndexInfo(
                storageEngine, operationContext(), indexBuildIdent));
        }
    }

    ASSERT_OK(indexer->insertAllDocumentsInCollection(operationContext(), getNSS()));
    ASSERT_OK(indexer->drainBackgroundWrites(operationContext(),
                                             RecoveryUnit::ReadSource::kNoTimestamp,
                                             IndexBuildInterceptor::DrainYieldPolicy::kNoYield,
                                             IndexBuildInterceptor::DrainPhase::kFinal));

    shard_role_details::getRecoveryUnit(operationContext())->abandonSnapshot();
    auto resumeInfo = index_builds::readAndParseResumeIndexInfo(
        storageEngine, operationContext(), ident::generateNewIndexBuildIdent(buildUUID));
    ASSERT_TRUE(resumeInfo);
    EXPECT_EQ(IndexBuildPhaseEnum::kDrainWrites, resumeInfo->getPhase());
    EXPECT_EQ(coll->uuid(), resumeInfo->getCollectionUUID());

    // Re-entering drain (second/third pass in production) must not error and must leave the
    // record intact. Subsequent calls hit firstDrain == false and skip the persist.
    ASSERT_OK(indexer->drainBackgroundWrites(operationContext(),
                                             RecoveryUnit::ReadSource::kNoTimestamp,
                                             IndexBuildInterceptor::DrainYieldPolicy::kNoYield,
                                             IndexBuildInterceptor::DrainPhase::kFinal));
    ASSERT_OK(indexer->drainBackgroundWrites(operationContext(),
                                             RecoveryUnit::ReadSource::kNoTimestamp,
                                             IndexBuildInterceptor::DrainYieldPolicy::kNoYield,
                                             IndexBuildInterceptor::DrainPhase::kFinal));
    shard_role_details::getRecoveryUnit(operationContext())->abandonSnapshot();
    auto laterResumeInfo = index_builds::readAndParseResumeIndexInfo(
        storageEngine, operationContext(), ident::generateNewIndexBuildIdent(buildUUID));
    ASSERT_TRUE(laterResumeInfo);
    EXPECT_EQ(IndexBuildPhaseEnum::kDrainWrites, laterResumeInfo->getPhase());
    EXPECT_EQ(resumeInfo->getCollectionUUID(), laterResumeInfo->getCollectionUUID());

    indexer->abortIndexBuild(operationContext(), coll, MultiIndexBlock::kNoopOnCleanUpFn);
}

TEST_F(MultiIndexBlockTest, ResumePdibDuringDrain) {
    unittest::ServerParameterGuard containerWritesEnabled{"featureFlagContainerWrites", true};
    unittest::ServerParameterGuard pdibEnabled{"featureFlagPrimaryDrivenIndexBuilds", true};
    unittest::ServerParameterGuard resumableEnabled{"featureFlagResumablePrimaryDrivenIndexBuilds",
                                                    true};

    static_cast<repl::ReplicationCoordinatorMock*>(
        repl::ReplicationCoordinator::get(getServiceContext()))
        ->alwaysAllowWrites(true);

    auto indexer = getIndexer();
    const auto buildUUID = UUID::gen();
    indexer->setBuildUUID(buildUUID);
    indexer->setIndexBuildMethod(IndexBuildMethodEnum::kPrimaryDriven);
    indexer->setContainerWriteBehavior(ContainerWriteBehavior::kReplicate);
    indexer->setIsResumable(true);

    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);
    CollectionWriter coll(operationContext(), &acq);

    auto storageEngine = operationContext()->getServiceContext()->getStorageEngine();
    auto indexBuildInfo =
        IndexBuildInfo(BSON("key" << BSON("a" << 1) << "name"
                                  << "a_1"
                                  << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                       "index-1",
                       *storageEngine);

    auto specs = unittest::assertGet(indexer->init(operationContext(),
                                                   coll,
                                                   {indexBuildInfo},
                                                   MultiIndexBlock::kNoopOnInitFn,
                                                   MultiIndexBlock::InitMode::SteadyState,
                                                   boost::none));
    EXPECT_EQ(1U, specs.size());

    {
        WriteUnitOfWork wuow(operationContext());
        ASSERT_OK(Helpers::insert(operationContext(), coll.get(), BSON("_id" << 0 << "a" << 1)));
        wuow.commit();
    }

    // Run the build through the drain phase so resume state is persisted with phase=kDrainWrites.
    ASSERT_OK(indexer->insertAllDocumentsInCollection(operationContext(), getNSS()));
    ASSERT_OK(indexer->drainBackgroundWrites(operationContext(),
                                             RecoveryUnit::ReadSource::kNoTimestamp,
                                             IndexBuildInterceptor::DrainYieldPolicy::kNoYield,
                                             IndexBuildInterceptor::DrainPhase::kFinal));

    // Insert a second document while the interceptor is still active so that it goes into the
    // side-writes table and is not yet drained. This entry must survive the simulated step-down
    // and be visible to the resumed build — verifying that init() reopens the existing table
    // (openExisting) rather than recreating it (immediate).
    {
        WriteUnitOfWork wuow(operationContext());
        ASSERT_OK(Helpers::insert(operationContext(), coll.get(), BSON("_id" << 1 << "a" << 2)));
        wuow.commit();
    }

    // Count committed records in an internal table by iterating its cursor.
    auto countRecords = [&](std::string_view ident) -> size_t {
        shard_role_details::getRecoveryUnit(operationContext())->abandonSnapshot();
        auto& ru = *shard_role_details::getRecoveryUnit(operationContext());
        auto rs = storageEngine->getEngine()->getInternalRecordStore(ru, ident, KeyFormat::Long);
        auto cursor = rs->getCursor(operationContext(), ru);
        size_t count = 0;
        while (cursor->next()) {
            ++count;
        }
        return count;
    };

    shard_role_details::getRecoveryUnit(operationContext())->abandonSnapshot();
    auto resumeInfo = index_builds::readAndParseResumeIndexInfo(
        storageEngine, operationContext(), ident::generateNewIndexBuildIdent(buildUUID));
    ASSERT_TRUE(resumeInfo);
    EXPECT_EQ(IndexBuildPhaseEnum::kDrainWrites, resumeInfo->getPhase());

    ASSERT_EQ(1U, resumeInfo->getIndexes().size());
    // All three ident fields must be propagated into the persisted resume state.
    EXPECT_EQ(*indexBuildInfo.sideWritesIdent, resumeInfo->getIndexes()[0].getSideWritesTable());
    ASSERT_TRUE(resumeInfo->getIndexes()[0].getSkippedRecordTrackerTable());
    EXPECT_EQ(*indexBuildInfo.skippedRecordsIdent,
              *resumeInfo->getIndexes()[0].getSkippedRecordTrackerTable());
    // storageIdentifier (sorter) is absent in kDrainWrites: the bulk load already completed.
    EXPECT_FALSE(resumeInfo->getIndexes()[0].getStorageIdentifier());

    // One pending side-writes entry exists before step-down.
    EXPECT_EQ(1u, countRecords(*indexBuildInfo.sideWritesIdent));

    // Simulate step-down: drop in-memory state without touching on-disk tables.
    indexer->markAsCleanedUp();

    // Simulate step-up resume: a new MultiIndexBlock for the same buildUUID initialized from the
    // persisted resume info.
    MultiIndexBlock resumedIndexer;
    resumedIndexer.setBuildUUID(buildUUID);
    resumedIndexer.setIndexBuildMethod(IndexBuildMethodEnum::kPrimaryDriven);
    resumedIndexer.setContainerWriteBehavior(ContainerWriteBehavior::kReplicate);
    resumedIndexer.setIsResumable(true);

    auto resumedSpecs =
        unittest::assertGet(resumedIndexer.init(operationContext(),
                                                coll,
                                                {indexBuildInfo},
                                                MultiIndexBlock::kNoopOnInitFn,
                                                MultiIndexBlock::InitMode::SteadyState,
                                                resumeInfo));
    EXPECT_EQ(1U, resumedSpecs.size());
    // The side-writes entry must still be present: init() must have reopened the existing table
    // (openExisting) rather than dropping and recreating it (immediate). If the table were
    // recreated, this count would be 0 and the pending write would be silently lost.
    EXPECT_EQ(1u, countRecords(*indexBuildInfo.sideWritesIdent));

    // drainBackgroundWrites also implicitly verifies that _phase was set from resumeInfo: the
    // function has an invariant requiring _phase == kBulkLoad || kDrainWrites, which would fire
    // if init() had left _phase at its default kInitialized.
    ASSERT_OK(
        resumedIndexer.drainBackgroundWrites(operationContext(),
                                             RecoveryUnit::ReadSource::kNoTimestamp,
                                             IndexBuildInterceptor::DrainYieldPolicy::kNoYield,
                                             IndexBuildInterceptor::DrainPhase::kFinal));
    // All side-writes were drained by the resumed build.
    EXPECT_EQ(0u, countRecords(*indexBuildInfo.sideWritesIdent));

    resumedIndexer.abortIndexBuild(operationContext(), coll, MultiIndexBlock::kNoopOnCleanUpFn);
}

// Verifies that a resumed PDIB persists resume state at the firstDrain transition even when this
// generation's collection scan inserts no new records (e.g. resumed from kCollectionScan or
// kBulkLoad phase with no remaining records to process in this generation).
TEST_F(MultiIndexBlockTest, ResumedPdibPersistsStateOnFirstDrainWithNoNewRecords) {
    unittest::ServerParameterGuard ffContainerWrites{"featureFlagContainerWrites", true};
    unittest::ServerParameterGuard ffPDIB{"featureFlagPrimaryDrivenIndexBuilds", true};
    unittest::ServerParameterGuard ffResumable{"featureFlagResumablePrimaryDrivenIndexBuilds",
                                               true};

    // Force frequent sorter spills so the first build's scan persists kCollectionScan state.
    auto prevMemLimitMB = maxIndexBuildMemoryUsageMegabytes.swap(1);
    ON_BLOCK_EXIT([prevMemLimitMB] { maxIndexBuildMemoryUsageMegabytes.store(prevMemLimitMB); });

    static_cast<repl::ReplicationCoordinatorMock*>(
        repl::ReplicationCoordinator::get(getServiceContext()))
        ->alwaysAllowWrites(true);

    const auto buildUUID = UUID::gen();
    auto configurePdib = [&](MultiIndexBlock& idx) {
        idx.setBuildUUID(buildUUID);
        idx.setIndexBuildMethod(IndexBuildMethodEnum::kPrimaryDriven);
        idx.setContainerWriteBehavior(ContainerWriteBehavior::kReplicate);
        idx.setIsResumable(true);
    };

    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);
    CollectionWriter coll(operationContext(), &acq);

    auto& engine = *operationContext()->getServiceContext()->getStorageEngine();
    auto indexBuildInfo =
        IndexBuildInfo(BSON("key" << BSON("a" << 1) << "name"
                                  << "a_1"
                                  << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                       "index-1",
                       engine);

    // Phase 1: original build runs the scan with low memory limit, triggering spills that
    // persist resume state at phase=kCollectionScan with a savedPosition mid-collection.
    {
        WriteUnitOfWork wuow(operationContext());
        std::string val(64 * 1024, 'a');
        for (auto i = 0; i < 20; ++i) {
            ASSERT_OK(
                Helpers::insert(operationContext(), coll.get(), BSON("_id" << i << "a" << val)));
        }
        wuow.commit();
    }

    auto& indexer = *getIndexer();
    configurePdib(indexer);
    ASSERT_OK(indexer.init(operationContext(),
                           coll,
                           {indexBuildInfo},
                           MultiIndexBlock::kNoopOnInitFn,
                           MultiIndexBlock::InitMode::SteadyState,
                           boost::none));
    ASSERT_OK(indexer.insertAllDocumentsInCollection(operationContext(), getNSS()));

    auto indexBuildIdent = ident::generateNewIndexBuildIdent(buildUUID);
    shard_role_details::getRecoveryUnit(operationContext())->abandonSnapshot();
    auto scanResumeInfo =
        index_builds::readAndParseResumeIndexInfo(&engine, operationContext(), indexBuildIdent);
    ASSERT_TRUE(scanResumeInfo);
    // `insertAllDocumentsInCollection` ends in dumpInsertsFromBulk, which advances the persisted
    // phase to kBulkLoad. To exercise the "resume from mid-scan" code path below, synthesize a
    // kCollectionScan resume info from what was just persisted.
    ASSERT_EQ(IndexBuildPhaseEnum::kBulkLoad, scanResumeInfo->getPhase());
    scanResumeInfo->setPhase(IndexBuildPhaseEnum::kCollectionScan);

    // Tear down in-memory state; on-disk side-writes / sorter container / resume record persist.
    indexer.markAsCleanedUp();

    // Phase 2: resume from kCollectionScan. Pass a RecordId past every record in the collection
    // as the resumeAfter so the resumed scan inserts nothing — _lastRecordIdInserted remains
    // boost::none, and the firstDrain persist is therefore gated by _wasResumed.
    MultiIndexBlock resumedIndexer;
    configurePdib(resumedIndexer);
    ASSERT_OK(resumedIndexer.init(operationContext(),
                                  coll,
                                  {indexBuildInfo},
                                  MultiIndexBlock::kNoopOnInitFn,
                                  MultiIndexBlock::InitMode::SteadyState,
                                  scanResumeInfo));

    // RecordIds for the 20 docs were assigned sequentially starting from 1, so RecordId(20)
    // is the last record. Scanning AFTER it finds nothing — _lastRecordIdInserted stays
    // boost::none, so the firstDrain persist is now gated solely on _wasResumed.
    ASSERT_OK(
        resumedIndexer.insertAllDocumentsInCollection(operationContext(), getNSS(), RecordId(20)));

    ASSERT_OK(
        resumedIndexer.drainBackgroundWrites(operationContext(),
                                             RecoveryUnit::ReadSource::kNoTimestamp,
                                             IndexBuildInterceptor::DrainYieldPolicy::kNoYield,
                                             IndexBuildInterceptor::DrainPhase::kFinal));

    shard_role_details::getRecoveryUnit(operationContext())->abandonSnapshot();
    auto drainResumeInfo =
        index_builds::readAndParseResumeIndexInfo(&engine, operationContext(), indexBuildIdent);
    ASSERT_TRUE(drainResumeInfo);
    EXPECT_EQ(IndexBuildPhaseEnum::kDrainWrites, drainResumeInfo->getPhase());

    resumedIndexer.abortIndexBuild(operationContext(), coll, MultiIndexBlock::kNoopOnCleanUpFn);
}

// Empty-collection PDIB short-circuits insertAllDocumentsInCollection before the bulk loader is
// initialized. Drain entry must skip the persist (rather than null-deref in _constructStateObject)
// and not leave a resume record on disk.
TEST_F(MultiIndexBlockTest, PdibSkipsResumeStateOnEmptyCollection) {
    unittest::ServerParameterGuard containerWritesEnabled{"featureFlagContainerWrites", true};
    unittest::ServerParameterGuard pdibEnabled{"featureFlagPrimaryDrivenIndexBuilds", true};
    unittest::ServerParameterGuard resumableEnabled{"featureFlagResumablePrimaryDrivenIndexBuilds",
                                                    true};

    static_cast<repl::ReplicationCoordinatorMock*>(
        repl::ReplicationCoordinator::get(getServiceContext()))
        ->alwaysAllowWrites(true);

    auto indexer = getIndexer();
    const auto buildUUID = UUID::gen();
    indexer->setBuildUUID(buildUUID);
    indexer->setIndexBuildMethod(IndexBuildMethodEnum::kPrimaryDriven);
    indexer->setContainerWriteBehavior(ContainerWriteBehavior::kReplicate);
    indexer->setIsResumable(true);

    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);
    CollectionWriter coll(operationContext(), &acq);

    auto storageEngine = operationContext()->getServiceContext()->getStorageEngine();
    auto indexBuildInfo =
        IndexBuildInfo(BSON("key" << BSON("a" << 1) << "name"
                                  << "a_1"
                                  << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                       "index-1",
                       *storageEngine);

    auto specs = unittest::assertGet(indexer->init(operationContext(),
                                                   coll,
                                                   {indexBuildInfo},
                                                   MultiIndexBlock::kNoopOnInitFn,
                                                   MultiIndexBlock::InitMode::SteadyState,
                                                   boost::none));
    EXPECT_EQ(1U, specs.size());

    // No documents inserted: insertAllDocumentsInCollection short-circuits, bulk loader is
    // never created.
    ASSERT_OK(indexer->insertAllDocumentsInCollection(operationContext(), getNSS()));
    ASSERT_OK(indexer->drainBackgroundWrites(operationContext(),
                                             RecoveryUnit::ReadSource::kNoTimestamp,
                                             IndexBuildInterceptor::DrainYieldPolicy::kNoYield,
                                             IndexBuildInterceptor::DrainPhase::kFinal));

    {
        auto indexBuildIdent = ident::generateNewIndexBuildIdent(buildUUID);
        if (storageEngine->getEngine()->hasIdent(
                *shard_role_details::getRecoveryUnit(operationContext()), indexBuildIdent)) {
            shard_role_details::getRecoveryUnit(operationContext())->abandonSnapshot();
            EXPECT_FALSE(index_builds::readAndParseResumeIndexInfo(
                storageEngine, operationContext(), indexBuildIdent));
        }
    }

    indexer->abortIndexBuild(operationContext(), coll, MultiIndexBlock::kNoopOnCleanUpFn);
}

// With the resumable PDIB feature flag disabled, drainBackgroundWrites does not persist
// resume info even on the PDIB path.
TEST_F(MultiIndexBlockTest, PdibDoesNotPersistResumeStateWhenFeatureFlagOff) {
    unittest::ServerParameterGuard pdibEnabled{"featureFlagPrimaryDrivenIndexBuilds", true};
    unittest::ServerParameterGuard resumableDisabled{"featureFlagResumablePrimaryDrivenIndexBuilds",
                                                     false};

    auto indexer = getIndexer();
    const auto buildUUID = UUID::gen();
    indexer->setBuildUUID(buildUUID);
    indexer->setIndexBuildMethod(IndexBuildMethodEnum::kPrimaryDriven);
    // When the resumable PDIB feature flag is off, production code uses kDoNotReplicate. We
    // mirror that here so init() takes the non-replicated path (no resume table created).
    indexer->setContainerWriteBehavior(ContainerWriteBehavior::kDoNotReplicate);

    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);
    CollectionWriter coll(operationContext(), &acq);

    auto storageEngine = operationContext()->getServiceContext()->getStorageEngine();
    auto indexBuildInfo =
        IndexBuildInfo(BSON("key" << BSON("a" << 1) << "name"
                                  << "a_1"
                                  << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                       "index-1",
                       *storageEngine);

    auto specs = unittest::assertGet(indexer->init(operationContext(),
                                                   coll,
                                                   {indexBuildInfo},
                                                   MultiIndexBlock::kNoopOnInitFn,
                                                   MultiIndexBlock::InitMode::SteadyState,
                                                   boost::none));
    EXPECT_EQ(1U, specs.size());

    ASSERT_OK(indexer->insertAllDocumentsInCollection(operationContext(), getNSS()));
    ASSERT_OK(indexer->drainBackgroundWrites(operationContext(),
                                             RecoveryUnit::ReadSource::kNoTimestamp,
                                             IndexBuildInterceptor::DrainYieldPolicy::kNoYield,
                                             IndexBuildInterceptor::DrainPhase::kFinal));

    EXPECT_FALSE(storageEngine->getEngine()->hasIdent(
        *shard_role_details::getRecoveryUnit(operationContext()),
        ident::generateNewIndexBuildIdent(buildUUID)));

    indexer->abortIndexBuild(operationContext(), coll, MultiIndexBlock::kNoopOnCleanUpFn);
}

TEST_F(MultiIndexBlockTest, AbortWithoutCleanupDoesNotDropTables) {
    auto indexer = getIndexer();
    const auto buildUUID = UUID::gen();
    indexer->setBuildUUID(buildUUID);

    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);
    CollectionWriter coll(operationContext(), &acq);

    auto storageEngine = operationContext()->getServiceContext()->getStorageEngine();
    auto indexBuildInfo =
        IndexBuildInfo(BSON("key" << BSON("a" << 1) << "name"
                                  << "a_1"
                                  << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                       "index-1",
                       *storageEngine);

    auto specs = unittest::assertGet(indexer->init(operationContext(),
                                                   coll,
                                                   {indexBuildInfo},
                                                   MultiIndexBlock::kNoopOnInitFn,
                                                   MultiIndexBlock::InitMode::SteadyState,
                                                   boost::none));
    EXPECT_EQ(1U, specs.size());

    auto sideWritesIdent = *indexBuildInfo.sideWritesIdent;

    indexer->setIsResumable(true);
    indexer->abortWithoutCleanup(operationContext(), coll.get());

    // After abortWithoutCleanup, the ident should still exist and not be drop-pending.
    EXPECT_TRUE(storageEngine->getEngine()->hasIdent(
        *shard_role_details::getRecoveryUnit(operationContext()), sideWritesIdent));
    ASSERT_OK(storageEngine->immediatelyCompletePendingDrop(operationContext(), sideWritesIdent));
    EXPECT_TRUE(storageEngine->getEngine()->hasIdent(
        *shard_role_details::getRecoveryUnit(operationContext()), sideWritesIdent));
}

class MultiIndexBlockMetricsTest : public MultiIndexBlockTest,
                                   public ::testing::WithParamInterface<IndexBuildProtocol> {
protected:
    void setUp() override {
        MultiIndexBlockTest::setUp();
        switch (GetParam()) {
            case IndexBuildProtocol::kPrimaryDriven:
                _pdibEnabled.emplace("featureFlagPrimaryDrivenIndexBuilds", true);
                // Primary-driven index builds replicate their work through container writes, which
                // require this flag.
                _containerWritesEnabled.emplace("featureFlagContainerWrites", true);
                // Container writes refuse unless we're the primary; the fixture's mock returns
                // false from canAcceptWritesFor by default, so allow writes explicitly.
                static_cast<repl::ReplicationCoordinatorMock*>(
                    repl::ReplicationCoordinator::get(getServiceContext()))
                    ->alwaysAllowWrites(true);
                break;
            case IndexBuildProtocol::kSinglePhase:
            case IndexBuildProtocol::kTwoPhase:
                break;
        }
    }

    void configureIndexerForProtocol(MultiIndexBlock* indexer) {
        switch (GetParam()) {
            case IndexBuildProtocol::kPrimaryDriven:
                indexer->setBuildUUID(UUID::gen());
                indexer->setIndexBuildMethod(IndexBuildMethodEnum::kPrimaryDriven);
                indexer->setContainerWriteBehavior(ContainerWriteBehavior::kReplicate);
                break;
            case IndexBuildProtocol::kSinglePhase:
            case IndexBuildProtocol::kTwoPhase:
                break;
        }
    }

private:
    boost::optional<unittest::ServerParameterGuard> _pdibEnabled;
    boost::optional<unittest::ServerParameterGuard> _containerWritesEnabled;
};

// Returns the serverStatus value at metrics.indexBuilds.<metric>.
int64_t readIndexBuildsServerStatusMetric(std::string_view metric) {
    BSONObjBuilder bob;
    globalMetricTreeSet()[ClusterRole::None].appendTo(bob);
    const BSONObj root = bob.obj();
    return root["metrics"]["indexBuilds"][metric].numberLong();
}

// Returns the serverStatus value at metrics.indexBuilds.<phase>.<metric>.
int64_t readPerPhaseServerStatusMetric(std::string_view metric, std::string_view phase) {
    BSONObjBuilder bob;
    globalMetricTreeSet()[ClusterRole::None].appendTo(bob);
    const BSONObj root = bob.obj();
    return root["metrics"]["indexBuilds"][phase][metric].numberLong();
}

std::string protocolTestName(IndexBuildProtocol protocol) {
    switch (protocol) {
        case IndexBuildProtocol::kSinglePhase:
            return "SinglePhase";
        case IndexBuildProtocol::kTwoPhase:
            return "TwoPhase";
        case IndexBuildProtocol::kPrimaryDriven:
            return "PrimaryDriven";
    }
    MONGO_UNREACHABLE;
}

TEST_P(MultiIndexBlockMetricsTest, BasicMetrics) {
    // Builds two indexes over the collection and checks the collection-scan metrics.
    auto indexer = getIndexer();
    configureIndexerForProtocol(indexer);

    otel::metrics::OtelMetricsCapturer capturer;
    const auto scanPhaseAttrs = std::tuple{idl::serialize(IndexBuildPhaseEnum::kCollectionScan)};
    const auto bulkLoadPhaseAttrs = std::tuple{idl::serialize(IndexBuildPhaseEnum::kBulkLoad)};
    int64_t scannedBefore = 0;
    int64_t bytesScannedBefore = 0;
    int64_t keysGeneratedBefore = 0;
    int64_t bytesGeneratedBefore = 0;
    int64_t keysInsertedBefore = 0;
    int64_t bytesInsertedBefore = 0;
    int64_t scanMicrosBefore = 0;
    int64_t bulkLoadMicrosBefore = 0;
    const int64_t ssDocsScannedBefore = readIndexBuildsServerStatusMetric("docsScanned");
    const int64_t ssBytesScannedBefore = readIndexBuildsServerStatusMetric("bytesScanned");
    const int64_t ssScanKeysBefore =
        readPerPhaseServerStatusMetric("keysProcessed", "collectionScan");
    const int64_t ssScanBytesBefore =
        readPerPhaseServerStatusMetric("bytesProcessed", "collectionScan");
    const int64_t ssScanMicrosBefore =
        readPerPhaseServerStatusMetric("phaseDurationMicros", "collectionScan");
    const int64_t ssBulkLoadKeysBefore =
        readPerPhaseServerStatusMetric("keysProcessed", "bulkLoad");
    const int64_t ssBulkLoadBytesBefore =
        readPerPhaseServerStatusMetric("bytesProcessed", "bulkLoad");
    const int64_t ssBulkLoadMicrosBefore =
        readPerPhaseServerStatusMetric("phaseDurationMicros", "bulkLoad");
    if (capturer.canReadMetrics()) {
        scannedBefore =
            capturer.readInt64Counter(otel::metrics::MetricNames::kIndexBuildDocsScanned);
        bytesScannedBefore =
            capturer.readInt64Counter(otel::metrics::MetricNames::kIndexBuildBytesScanned);
        keysGeneratedBefore = capturer.readInt64Counter(
            otel::metrics::MetricNames::kIndexBuildKeysProcessed, scanPhaseAttrs);
        bytesGeneratedBefore = capturer.readInt64Counter(
            otel::metrics::MetricNames::kIndexBuildBytesProcessed, scanPhaseAttrs);
        keysInsertedBefore = capturer.readInt64Counter(
            otel::metrics::MetricNames::kIndexBuildKeysProcessed, bulkLoadPhaseAttrs);
        bytesInsertedBefore = capturer.readInt64Counter(
            otel::metrics::MetricNames::kIndexBuildBytesProcessed, bulkLoadPhaseAttrs);
        scanMicrosBefore = capturer.readInt64Counter(
            otel::metrics::MetricNames::kIndexBuildPhasesDuration, scanPhaseAttrs);
        bulkLoadMicrosBefore = capturer.readInt64Counter(
            otel::metrics::MetricNames::kIndexBuildPhasesDuration, bulkLoadPhaseAttrs);
    }

    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);
    CollectionWriter coll(operationContext(), &acq);

    auto storageEngine = operationContext()->getServiceContext()->getStorageEngine();
    auto spec1 =
        IndexBuildInfo(BSON("key" << BSON("a" << 1) << "name"
                                  << "a_1"
                                  << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                       "index-1",
                       *storageEngine);
    auto spec2 =
        IndexBuildInfo(BSON("key" << BSON("b" << 1) << "name"
                                  << "b_1"
                                  << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                       "index-2",
                       *storageEngine);
    constexpr size_t numIndexSpecs = 2;

    {
        WriteUnitOfWork wuow(operationContext());
        ASSERT_OK(indexer
                      ->init(operationContext(),
                             coll,
                             {spec1, spec2},
                             MultiIndexBlock::kNoopOnInitFn,
                             MultiIndexBlock::InitMode::SteadyState,
                             boost::none)
                      .getStatus());
        wuow.commit();
    }

    {
        WriteUnitOfWork wuow(operationContext());
        ASSERT_OK(Helpers::insert(operationContext(), coll.get(), BSON("_id" << 0 << "a" << 1)));
        ASSERT_OK(Helpers::insert(operationContext(), coll.get(), BSON("_id" << 1 << "a" << 2)));
        wuow.commit();
    }
    constexpr size_t numDocsInColl = 2;

    ASSERT_OK(indexer->insertAllDocumentsInCollection(operationContext(), getNSS()));
    ASSERT_OK(indexer->drainBackgroundWrites(operationContext(),
                                             RecoveryUnit::ReadSource::kNoTimestamp,
                                             IndexBuildInterceptor::DrainYieldPolicy::kNoYield,
                                             IndexBuildInterceptor::DrainPhase::kFinal));

    EXPECT_EQ(readIndexBuildsServerStatusMetric("docsScanned"),
              ssDocsScannedBefore + numDocsInColl);
    EXPECT_GT(readIndexBuildsServerStatusMetric("bytesScanned"), ssBytesScannedBefore);
    EXPECT_EQ(readPerPhaseServerStatusMetric("keysProcessed", "collectionScan"),
              ssScanKeysBefore + (numDocsInColl * numIndexSpecs));
    EXPECT_GT(readPerPhaseServerStatusMetric("bytesProcessed", "collectionScan"),
              ssScanBytesBefore);
    EXPECT_GT(readPerPhaseServerStatusMetric("phaseDurationMicros", "collectionScan"),
              ssScanMicrosBefore);
    EXPECT_EQ(readPerPhaseServerStatusMetric("keysProcessed", "bulkLoad"),
              ssBulkLoadKeysBefore + (numDocsInColl * numIndexSpecs));
    EXPECT_GT(readPerPhaseServerStatusMetric("bytesProcessed", "bulkLoad"), ssBulkLoadBytesBefore);
    EXPECT_GT(readPerPhaseServerStatusMetric("phaseDurationMicros", "bulkLoad"),
              ssBulkLoadMicrosBefore);

    if (capturer.canReadMetrics()) {
        EXPECT_EQ(capturer.readInt64Counter(otel::metrics::MetricNames::kIndexBuildDocsScanned),
                  scannedBefore + numDocsInColl);
        EXPECT_GT(capturer.readInt64Counter(otel::metrics::MetricNames::kIndexBuildBytesScanned),
                  bytesScannedBefore);
        EXPECT_EQ(capturer.readInt64Counter(otel::metrics::MetricNames::kIndexBuildKeysProcessed,
                                            scanPhaseAttrs),
                  keysGeneratedBefore + (numDocsInColl * numIndexSpecs));
        EXPECT_GT(capturer.readInt64Counter(otel::metrics::MetricNames::kIndexBuildBytesProcessed,
                                            scanPhaseAttrs),
                  bytesGeneratedBefore);
        EXPECT_EQ(capturer.readInt64Counter(otel::metrics::MetricNames::kIndexBuildKeysProcessed,
                                            bulkLoadPhaseAttrs),
                  keysInsertedBefore + (numDocsInColl * numIndexSpecs));
        EXPECT_GT(capturer.readInt64Counter(otel::metrics::MetricNames::kIndexBuildBytesProcessed,
                                            bulkLoadPhaseAttrs),
                  bytesInsertedBefore);
        EXPECT_GT(capturer.readInt64Counter(otel::metrics::MetricNames::kIndexBuildPhasesDuration,
                                            scanPhaseAttrs),
                  scanMicrosBefore);
        EXPECT_GT(capturer.readInt64Counter(otel::metrics::MetricNames::kIndexBuildPhasesDuration,
                                            bulkLoadPhaseAttrs),
                  bulkLoadMicrosBefore);
    }

    {
        WriteUnitOfWork wuow(operationContext());
        ASSERT_OK(indexer->commit(operationContext(),
                                  coll.getWritableCollection(operationContext()),
                                  MultiIndexBlock::kNoopOnCreateEachFn,
                                  MultiIndexBlock::kNoopOnCommitFn));
        wuow.commit();
    }

    // Same validation as before commit().
    if (capturer.canReadMetrics()) {
        EXPECT_EQ(capturer.readInt64Counter(otel::metrics::MetricNames::kIndexBuildDocsScanned),
                  scannedBefore + numDocsInColl);
        EXPECT_GT(capturer.readInt64Counter(otel::metrics::MetricNames::kIndexBuildBytesScanned),
                  bytesScannedBefore);
        EXPECT_EQ(capturer.readInt64Counter(otel::metrics::MetricNames::kIndexBuildKeysProcessed,
                                            scanPhaseAttrs),
                  keysGeneratedBefore + (numDocsInColl * numIndexSpecs));
        EXPECT_EQ(capturer.readInt64Counter(otel::metrics::MetricNames::kIndexBuildKeysProcessed,
                                            bulkLoadPhaseAttrs),
                  keysInsertedBefore + (numDocsInColl * numIndexSpecs));
        EXPECT_GT(capturer.readInt64Counter(otel::metrics::MetricNames::kIndexBuildPhasesDuration,
                                            scanPhaseAttrs),
                  scanMicrosBefore);
        EXPECT_GT(capturer.readInt64Counter(otel::metrics::MetricNames::kIndexBuildPhasesDuration,
                                            bulkLoadPhaseAttrs),
                  bulkLoadMicrosBefore);
    }
}

TEST_P(MultiIndexBlockMetricsTest, WriteStatsCountKeysAndBytesWrittenToIndexTables) {
    auto indexer = getIndexer();
    configureIndexerForProtocol(indexer);

    otel::metrics::OtelMetricsCapturer capturer;
    const auto bulkLoadPhaseAttrs = std::tuple{idl::serialize(IndexBuildPhaseEnum::kBulkLoad)};
    const auto drainPhaseAttrs = std::tuple{idl::serialize(IndexBuildPhaseEnum::kDrainWrites)};

    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);
    CollectionWriter coll(operationContext(), &acq);

    auto storageEngine = operationContext()->getServiceContext()->getStorageEngine();
    auto indexBuildInfo =
        IndexBuildInfo(BSON("key" << BSON("a" << 1) << "name"
                                  << "a_1"
                                  << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                       "index-1",
                       *storageEngine);

    // Nothing has been written to an index table yet.
    EXPECT_EQ(indexer->getIndexTableWrites().numKeysWrittenBulkLoad, 0);
    EXPECT_EQ(indexer->getIndexTableWrites().numBytesWrittenBulkLoad, 0);
    EXPECT_EQ(indexer->getIndexTableWrites().numKeysWrittenSideWritesDrain, 0);
    EXPECT_EQ(indexer->getIndexTableWrites().numBytesWrittenSideWritesDrain, 0);

    {
        WriteUnitOfWork wuow(operationContext());
        ASSERT_OK(indexer
                      ->init(operationContext(),
                             coll,
                             {indexBuildInfo},
                             MultiIndexBlock::kNoopOnInitFn,
                             MultiIndexBlock::InitMode::SteadyState,
                             boost::none)
                      .getStatus());
        wuow.commit();
    }

    {
        WriteUnitOfWork wuow(operationContext());
        ASSERT_OK(Helpers::insert(operationContext(), coll.get(), BSON("_id" << 0 << "a" << 1)));
        ASSERT_OK(Helpers::insert(operationContext(), coll.get(), BSON("_id" << 1 << "a" << 2)));
        wuow.commit();
    }
    constexpr int64_t numDocsInColl = 2;

    // The size of a key string with one field.
    const auto sampleKeyStringSize =
        static_cast<int64_t>(key_string::HeapBuilder(key_string::Version::kLatestVersion,
                                                     BSON("" << 1),
                                                     Ordering::make(BSON("x" << 1)),
                                                     RecordId(1))
                                 .getSize());
    const int64_t expectedKeyStringBytes = sampleKeyStringSize * numDocsInColl;

    // Scans the collection and bulk loads the sorted keys into the index table.
    ASSERT_OK(indexer->insertAllDocumentsInCollection(operationContext(), getNSS()));

    const auto afterBulkLoad = indexer->getIndexTableWrites();
    EXPECT_EQ(afterBulkLoad.numKeysWrittenBulkLoad, numDocsInColl);
    EXPECT_EQ(afterBulkLoad.numBytesWrittenBulkLoad, expectedKeyStringBytes);
    // We should not have recorded any side writes.
    EXPECT_EQ(afterBulkLoad.numKeysWrittenSideWritesDrain, 0);
    EXPECT_EQ(afterBulkLoad.numBytesWrittenSideWritesDrain, 0);

    if (capturer.canReadMetrics()) {
        EXPECT_EQ(capturer.readInt64Counter(otel::metrics::MetricNames::kIndexBuildKeysProcessed,
                                            bulkLoadPhaseAttrs),
                  afterBulkLoad.numKeysWrittenBulkLoad);
        EXPECT_EQ(capturer.readInt64Counter(otel::metrics::MetricNames::kIndexBuildBytesProcessed,
                                            bulkLoadPhaseAttrs),
                  afterBulkLoad.numBytesWrittenBulkLoad);
    }

    ASSERT_OK(indexer->drainBackgroundWrites(operationContext(),
                                             RecoveryUnit::ReadSource::kNoTimestamp,
                                             IndexBuildInterceptor::DrainYieldPolicy::kNoYield,
                                             IndexBuildInterceptor::DrainPhase::kFinal));

    const auto afterDrain = indexer->getIndexTableWrites();
    EXPECT_EQ(afterDrain.numKeysWrittenSideWritesDrain, numDocsInColl);
    EXPECT_EQ(afterDrain.numBytesWrittenSideWritesDrain, expectedKeyStringBytes);
    // The bulk load metrics should not have changed.
    EXPECT_EQ(afterDrain.numKeysWrittenBulkLoad, afterBulkLoad.numKeysWrittenBulkLoad);
    EXPECT_EQ(afterDrain.numBytesWrittenBulkLoad, afterBulkLoad.numBytesWrittenBulkLoad);

    if (capturer.canReadMetrics()) {
        EXPECT_EQ(capturer.readInt64Counter(otel::metrics::MetricNames::kIndexBuildBytesProcessed,
                                            drainPhaseAttrs),
                  afterDrain.numBytesWrittenSideWritesDrain);
        EXPECT_EQ(afterDrain.numKeysWrittenSideWritesDrain,
                  capturer.readInt64Counter(otel::metrics::MetricNames::kIndexBuildKeysProcessed,
                                            drainPhaseAttrs));
    }

    {
        WriteUnitOfWork wuow(operationContext());
        ASSERT_OK(indexer->commit(operationContext(),
                                  coll.getWritableCollection(operationContext()),
                                  MultiIndexBlock::kNoopOnCreateEachFn,
                                  MultiIndexBlock::kNoopOnCommitFn));
        wuow.commit();
    }
}

INSTANTIATE_TEST_SUITE_P(,
                         MultiIndexBlockMetricsTest,
                         ::testing::Values(IndexBuildProtocol::kSinglePhase,
                                           IndexBuildProtocol::kPrimaryDriven),
                         [](const ::testing::TestParamInfo<IndexBuildProtocol>& info) {
                             return protocolTestName(info.param);
                         });

TEST_F(MultiIndexBlockTest, AbortWithNoCommitTimestampDropsImmediately) {
    auto indexer = getIndexer();

    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);
    CollectionWriter coll(operationContext(), &acq);

    auto storageEngine = operationContext()->getServiceContext()->getStorageEngine();
    auto indexBuildInfo =
        IndexBuildInfo(BSON("key" << BSON("a" << 1) << "name"
                                  << "a_1"
                                  << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                       "index-1",
                       *storageEngine);

    auto specs = unittest::assertGet(indexer->init(operationContext(),
                                                   coll,
                                                   {indexBuildInfo},
                                                   MultiIndexBlock::kNoopOnInitFn,
                                                   MultiIndexBlock::InitMode::SteadyState,
                                                   boost::none));
    EXPECT_EQ(1U, specs.size());

    auto sideWritesIdent = *indexBuildInfo.sideWritesIdent;
    EXPECT_TRUE(storageEngine->getEngine()->hasIdent(
        *shard_role_details::getRecoveryUnit(operationContext()), sideWritesIdent));

    indexer->abortIndexBuild(operationContext(), coll, MultiIndexBlock::kNoopOnCleanUpFn);

    // The ident is still in WiredTiger, pending drop in the reaper.
    EXPECT_TRUE(storageEngine->getEngine()->hasIdent(
        *shard_role_details::getRecoveryUnit(operationContext()), sideWritesIdent));

    // Without a commit timestamp, the drop is registered as Immediate.
    ASSERT_OK(storageEngine->immediatelyCompletePendingDrop(operationContext(), sideWritesIdent));
    EXPECT_FALSE(storageEngine->getEngine()->hasIdent(
        *shard_role_details::getRecoveryUnit(operationContext()), sideWritesIdent));
}

// OpObserver that records onContainerInsert/onContainerUpdate calls so tests can verify that
// _writeStateToContainer went through the container_write path (which fires the observer).
class ResumeStateContainerInsertObserver : public OpObserverNoop {
public:
    // Keep the batched base-class overloads visible; they fan out to the single-op overrides below.
    using OpObserverNoop::onContainerInsert;

    void onContainerInsert(OperationContext*,
                           std::string_view ident,
                           int64_t key,
                           std::span<const char> value) override {
        inserts.push_back({std::string{ident}, key, std::string{value.begin(), value.end()}});
    }

    void onContainerInsert(OperationContext*,
                           std::string_view ident,
                           std::span<const char> key,
                           std::span<const char> value) override {
        inserts.push_back({std::string{ident},
                           std::string{key.begin(), key.end()},
                           std::string{value.begin(), value.end()}});
    }

    void onContainerUpdate(OperationContext*,
                           std::string_view ident,
                           int64_t key,
                           std::span<const char> value) override {
        updates.push_back({std::string{ident}, key, std::string{value.begin(), value.end()}});
    }

    void onContainerUpdate(OperationContext*,
                           std::string_view ident,
                           std::span<const char> key,
                           std::span<const char> value) override {
        updates.push_back({std::string{ident},
                           std::string{key.begin(), key.end()},
                           std::string{value.begin(), value.end()}});
    }

    struct Op {
        std::string ident;
        std::variant<int64_t, std::string> key;
        std::string value;
    };
    std::vector<Op> inserts;
    std::vector<Op> updates;

    size_t countInsertsForIdent(std::string_view ident) const {
        return std::count_if(
            inserts.begin(), inserts.end(), [&](const Op& op) { return op.ident == ident; });
    }

    size_t countUpdatesForIdent(std::string_view ident) const {
        return std::count_if(
            updates.begin(), updates.end(), [&](const Op& op) { return op.ident == ident; });
    }
};

ResumeStateContainerInsertObserver& installResumeStateContainerObserver(OperationContext* opCtx) {
    auto observer = std::make_unique<ResumeStateContainerInsertObserver>();
    auto* ptr = observer.get();
    opCtx->getServiceContext()->resetOpObserver_forTest(std::move(observer));
    return *ptr;
}

// container_write::insert requires the node to be primary so the OpObserver fires for the
// container namespace.
void promoteMockReplCoordToPrimary(ServiceContext* service) {
    auto* replCoord =
        dynamic_cast<repl::ReplicationCoordinatorMock*>(repl::ReplicationCoordinator::get(service));
    ASSERT(replCoord);
    ASSERT_OK(replCoord->setFollowerMode(repl::MemberState::RS_PRIMARY));
}

// Tests that a resumed primary-driven build clears its resume count when it persists resume state,
// and keeps it otherwise.
class ResumedPdibResumeCountTest : public MultiIndexBlockTest {
protected:
    void setUp() override {
        MultiIndexBlockTest::setUp();
        static_cast<repl::ReplicationCoordinatorMock*>(
            repl::ReplicationCoordinator::get(getServiceContext()))
            ->alwaysAllowWrites(true);
    }

    void configure(MultiIndexBlock& indexer) {
        indexer.setBuildUUID(_buildUUID);
        indexer.setIndexBuildMethod(IndexBuildMethodEnum::kPrimaryDriven);
        indexer.setContainerWriteBehavior(ContainerWriteBehavior::kReplicate);
        indexer.setIsResumable(true);
    }

    IndexBuildInfo makeIndexBuildInfo() {
        return IndexBuildInfo(BSON("key" << BSON("a" << 1) << "name"
                                         << "a_1"
                                         << "v"
                                         << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                              "index-1",
                              *getServiceContext()->getStorageEngine());
    }

    CollectionAcquisition acquireForWrite(LockMode mode) {
        return acquireCollection(
            operationContext(),
            CollectionAcquisitionRequest(getNSS(),
                                         PlacementConcern::kPretendUnsharded,
                                         repl::ReadConcernArgs::get(operationContext()),
                                         AcquisitionPrerequisites::kWrite),
            mode);
    }

    CollectionAcquisition acquireExclusive() {
        return acquireCollection(
            operationContext(),
            CollectionAcquisitionRequest::fromOpCtx(
                operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
            MODE_X);
    }

    // Inserts documents whose indexed value is 'valueBytes' long. The default overflows a 1 MB
    // sorter budget within a few documents.
    void insertDocs(CollectionWriter& coll, int begin, int end, size_t valueBytes = 64 * 1024) {
        WriteUnitOfWork wuow(operationContext());
        std::string val(valueBytes, 'a');
        for (auto i = begin; i < end; ++i) {
            ASSERT_OK(
                Helpers::insert(operationContext(), coll.get(), BSON("_id" << i << "a" << val)));
        }
        wuow.commit();
    }

    std::string ident() const {
        return ident::generateNewIndexBuildIdent(_buildUUID);
    }

    ResumeIndexInfo readResumeInfo() {
        shard_role_details::getRecoveryUnit(operationContext())->abandonSnapshot();
        auto info = index_builds::readAndParseResumeIndexInfo(
            getServiceContext()->getStorageEngine(), operationContext(), ident());
        ASSERT_TRUE(info);
        return *info;
    }

    // Runs 'run' on a first build of 'indexBuildInfo', then drops its in-memory state the way a
    // step-down does and returns its persisted resume info.
    template <typename Fn>
    ResumeIndexInfo runFirstBuild(CollectionWriter& coll,
                                  const IndexBuildInfo& indexBuildInfo,
                                  Fn&& run) {
        auto& indexer = *getIndexer();
        configure(indexer);
        ASSERT_OK(indexer.init(operationContext(),
                               coll,
                               {indexBuildInfo},
                               MultiIndexBlock::kNoopOnInitFn,
                               MultiIndexBlock::InitMode::SteadyState,
                               boost::none));
        run(indexer);
        auto info = readResumeInfo();
        indexer.markAsCleanedUp();
        return info;
    }

    // Writes 'resumesWithoutProgress' into the metadata record and returns the resume info a
    // resumed build starts from.
    ResumeIndexInfo markResumed(ResumeIndexInfo info, int resumesWithoutProgress) {
        info.setResumesWithoutProgress(resumesWithoutProgress);
        auto obj = info.getMetadata().toBSON();
        LazyRecordStore table(
            operationContext(), ident(), LazyRecordStore::CreateMode::openExisting);
        auto& container = std::get<std::reference_wrapper<IntegerKeyedContainer>>(
                              table.getTableOrThrow().getContainer())
                              .get();
        auto& ru = *shard_role_details::getRecoveryUnit(operationContext());
        Lock::GlobalLock lk(operationContext(), MODE_IX);
        WriteUnitOfWork wuow(operationContext());
        ASSERT_OK(container_write::update(operationContext(),
                                          ru,
                                          container,
                                          index_builds::primary_driven::metadataKey,
                                          {obj.objdata(), static_cast<size_t>(obj.objsize())}));
        wuow.commit();
        return info;
    }

    void initResumed(MultiIndexBlock& resumed,
                     CollectionWriter& coll,
                     const IndexBuildInfo& indexBuildInfo,
                     const ResumeIndexInfo& resumeInfo) {
        configure(resumed);
        ASSERT_OK(resumed.init(operationContext(),
                               coll,
                               {indexBuildInfo},
                               MultiIndexBlock::kNoopOnInitFn,
                               MultiIndexBlock::InitMode::SteadyState,
                               resumeInfo));
    }

    void drain(MultiIndexBlock& indexer) {
        ASSERT_OK(indexer.drainBackgroundWrites(operationContext(),
                                                RecoveryUnit::ReadSource::kNoTimestamp,
                                                IndexBuildInterceptor::DrainYieldPolicy::kNoYield,
                                                IndexBuildInterceptor::DrainPhase::kFinal));
    }

    ResumeIndexInfo stageDrain(CollectionWriter& coll, const IndexBuildInfo& indexBuildInfo) {
        insertDocs(coll, 0, 1, /*valueBytes=*/16);
        auto info = runFirstBuild(coll, indexBuildInfo, [&](MultiIndexBlock& indexer) {
            ASSERT_OK(indexer.insertAllDocumentsInCollection(operationContext(), getNSS()));
            drain(indexer);
        });
        EXPECT_EQ(IndexBuildPhaseEnum::kDrainWrites, info.getPhase());
        return info;
    }

    boost::optional<int> storedResumesWithoutProgress() {
        return readResumeInfo().getResumesWithoutProgress();
    }

    // Whether 'observer' saw the metadata record rewritten without the count while in 'phase'.
    bool clearedInPhase(const ResumeStateContainerInsertObserver& observer,
                        IndexBuildPhaseEnum phase) {
        for (const auto& op : observer.updates) {
            if (op.ident != ident() || !std::holds_alternative<int64_t>(op.key) ||
                std::get<int64_t>(op.key) != index_builds::primary_driven::metadataKey) {
                continue;
            }
            auto metadata = IndexBuildMetadata::parse(BSONObj(op.value.data()),
                                                      IDLParserContext("IndexBuildMetadata"));
            if (metadata.getPhase() == phase && !metadata.getResumesWithoutProgress()) {
                return true;
            }
        }
        return false;
    }

    // TODO (SERVER-116165): Remove.
    unittest::ServerParameterGuard _ffContainerWrites{"featureFlagContainerWrites", true};
    unittest::ServerParameterGuard _ffPDIB{"featureFlagPrimaryDrivenIndexBuilds", true};
    unittest::ServerParameterGuard _ffResumable{"featureFlagResumablePrimaryDrivenIndexBuilds",
                                                true};
    UUID _buildUUID = UUID::gen();
};

TEST_F(ResumedPdibResumeCountTest, ScanProgressClearsResumeCount) {
    // A spill during a resumed scan clears the resume count.
    auto prevMemLimitMB = maxIndexBuildMemoryUsageMegabytes.swap(1);
    ON_BLOCK_EXIT([prevMemLimitMB] { maxIndexBuildMemoryUsageMegabytes.store(prevMemLimitMB); });
    auto acq = acquireExclusive();
    CollectionWriter coll(operationContext(), &acq);
    auto indexBuildInfo = makeIndexBuildInfo();

    insertDocs(coll, 0, 20);
    auto info = runFirstBuild(coll, indexBuildInfo, [&](MultiIndexBlock& indexer) {
        ASSERT_OK(indexer.insertAllDocumentsInCollection(operationContext(), getNSS()));
    });
    // Resume mid-scan, with more documents left to scan than fit in memory.
    info.setPhase(IndexBuildPhaseEnum::kCollectionScan);
    insertDocs(coll, 20, 40);
    // A first resume records 0, which progress will clear.
    auto resumeInfo = markResumed(info, 0);

    auto& observer = installResumeStateContainerObserver(operationContext());
    MultiIndexBlock resumed;
    initResumed(resumed, coll, indexBuildInfo, resumeInfo);
    ASSERT_OK(resumed.insertAllDocumentsInCollection(operationContext(), getNSS(), RecordId(20)));

    EXPECT_TRUE(clearedInPhase(observer, IndexBuildPhaseEnum::kCollectionScan));
    resumed.abortIndexBuild(operationContext(), coll, MultiIndexBlock::kNoopOnCleanUpFn);
}

TEST_F(ResumedPdibResumeCountTest, ScanWithoutResumeStateWriteKeepsResumeCount) {
    // A resumed scan that spills nothing keeps the resume count while it scans.
    auto prevMemLimitMB = maxIndexBuildMemoryUsageMegabytes.swap(1);
    ON_BLOCK_EXIT([prevMemLimitMB] { maxIndexBuildMemoryUsageMegabytes.store(prevMemLimitMB); });
    auto acq = acquireExclusive();
    CollectionWriter coll(operationContext(), &acq);
    auto indexBuildInfo = makeIndexBuildInfo();

    insertDocs(coll, 0, 20, /*valueBytes=*/16);
    auto info = runFirstBuild(coll, indexBuildInfo, [&](MultiIndexBlock& indexer) {
        ASSERT_OK(indexer.insertAllDocumentsInCollection(operationContext(), getNSS()));
    });
    info.setPhase(IndexBuildPhaseEnum::kCollectionScan);
    // Few, small documents left to scan, so the resumed scan doesn't fill memory.
    insertDocs(coll, 20, 22, /*valueBytes=*/16);
    auto resumeInfo = markResumed(info, 1);

    auto& observer = installResumeStateContainerObserver(operationContext());
    MultiIndexBlock resumed;
    initResumed(resumed, coll, indexBuildInfo, resumeInfo);
    ASSERT_OK(resumed.insertAllDocumentsInCollection(operationContext(), getNSS(), RecordId(20)));

    EXPECT_FALSE(clearedInPhase(observer, IndexBuildPhaseEnum::kCollectionScan));
    resumed.abortIndexBuild(operationContext(), coll, MultiIndexBlock::kNoopOnCleanUpFn);
}

TEST_F(ResumedPdibResumeCountTest, ScanToLoadPhaseChangeClearsResumeCount) {
    unittest::ServerParameterGuard memLimit{"maxIndexBuildMemoryUsageMegabytes", 1};
    auto opCtx = operationContext();
    auto acq = acquireExclusive();
    CollectionWriter coll(opCtx, &acq);
    auto indexBuildInfo = makeIndexBuildInfo();

    insertDocs(coll, 0, 20);
    auto info = runFirstBuild(coll, indexBuildInfo, [&](MultiIndexBlock& indexer) {
        ASSERT_OK(indexer.insertAllDocumentsInCollection(opCtx, getNSS()));
    });
    ASSERT_TRUE(info.getIndexes()[0].getLastSpilledRecordId());
    ASSERT_EQ(RecordId(20), *info.getIndexes()[0].getLastSpilledRecordId());
    // Resume at the end of the scan so no new scan checkpoint can clear the resume count first.
    info.setPhase(IndexBuildPhaseEnum::kCollectionScan);
    MultiIndexBlock resumed;
    initResumed(resumed, coll, indexBuildInfo, markResumed(info, 1));
    ASSERT_EQ(1, storedResumesWithoutProgress());

    auto& observer = installResumeStateContainerObserver(opCtx);
    ASSERT_OK(resumed.insertAllDocumentsInCollection(opCtx, getNSS(), RecordId(20)));

    EXPECT_EQ(IndexBuildPhaseEnum::kBulkLoad, readResumeInfo().getPhase());
    EXPECT_FALSE(storedResumesWithoutProgress());
    EXPECT_FALSE(clearedInPhase(observer, IndexBuildPhaseEnum::kCollectionScan));
    EXPECT_TRUE(clearedInPhase(observer, IndexBuildPhaseEnum::kBulkLoad));
    // Only the phase's metadata write should occur, with no per-index checkpoints.
    EXPECT_EQ(1, observer.countUpdatesForIdent(ident()));
    resumed.abortIndexBuild(opCtx, coll, MultiIndexBlock::kNoopOnCleanUpFn);
}

TEST_F(ResumedPdibResumeCountTest, LoadProgressClearsResumeCount) {
    // A periodic load write clears the resume count, before the load phase ends.
    auto prevMemLimitMB = maxIndexBuildMemoryUsageMegabytes.swap(1);
    ON_BLOCK_EXIT([prevMemLimitMB] { maxIndexBuildMemoryUsageMegabytes.store(prevMemLimitMB); });
    auto indexBuildInfo = makeIndexBuildInfo();

    MultiIndexBlock resumed;
    {
        auto acq = acquireForWrite(MODE_X);
        CollectionWriter coll(operationContext(), &acq);
        insertDocs(coll, 0, 20);
        auto info = runFirstBuild(coll, indexBuildInfo, [&](MultiIndexBlock& indexer) {
            // Persist no load position, so the resumed build loads everything again.
            unittest::ServerParameterGuard loadInterval{
                "primaryDrivenIndexBuildLoadResumeStateWriteIntervalKeys", 1000};
            ASSERT_OK(indexer.insertAllDocumentsInCollection(operationContext(), getNSS()));
        });
        ASSERT_EQ(IndexBuildPhaseEnum::kBulkLoad, info.getPhase());
        // Empty the index again, as if the load hadn't reached it, so the resumed load writes keys.
        index_builds::primary_driven::deleteAllIndexEntries(
            operationContext(), getNSS().dbName(), coll->uuid(), {indexBuildInfo});
        initResumed(resumed, coll, indexBuildInfo, markResumed(info, 0));
    }

    auto& observer = installResumeStateContainerObserver(operationContext());
    {
        unittest::ServerParameterGuard loadInterval{
            "primaryDrivenIndexBuildLoadResumeStateWriteIntervalKeys", 1};
        unittest::ServerParameterGuard batchSize{"primaryDrivenIndexBuildIndexInsertionBatchSize",
                                                 1};
        auto acq = acquireForWrite(MODE_IX);
        ASSERT_OK(resumed.dumpInsertsFromBulk(operationContext(), acq));
    }
    EXPECT_FALSE(storedResumesWithoutProgress());
    // Check that the resume count was only cleared once.
    EXPECT_EQ(1,
              std::count_if(observer.updates.begin(), observer.updates.end(), [&](const auto& op) {
                  return op.ident == ident() && std::holds_alternative<int64_t>(op.key) &&
                      std::get<int64_t>(op.key) == index_builds::primary_driven::metadataKey;
              }));

    auto acq = acquireForWrite(MODE_X);
    CollectionWriter coll(operationContext(), &acq);
    resumed.abortIndexBuild(operationContext(), coll, MultiIndexBlock::kNoopOnCleanUpFn);
}

TEST_F(ResumedPdibResumeCountTest, LoadWithoutResumeStateWriteKeepsResumeCount) {
    // A resumed load whose keys are all in the index already writes no new resume state and keeps
    // the resume count.
    auto prevMemLimitMB = maxIndexBuildMemoryUsageMegabytes.swap(1);
    ON_BLOCK_EXIT([prevMemLimitMB] { maxIndexBuildMemoryUsageMegabytes.store(prevMemLimitMB); });
    auto indexBuildInfo = makeIndexBuildInfo();

    MultiIndexBlock resumed;
    {
        auto acq = acquireForWrite(MODE_X);
        CollectionWriter coll(operationContext(), &acq);
        insertDocs(coll, 0, 20);
        auto info = runFirstBuild(coll, indexBuildInfo, [&](MultiIndexBlock& indexer) {
            // Persist no load position, so the resumed build reads every key again.
            unittest::ServerParameterGuard loadInterval{
                "primaryDrivenIndexBuildLoadResumeStateWriteIntervalKeys", 1000};
            ASSERT_OK(indexer.insertAllDocumentsInCollection(operationContext(), getNSS()));
        });
        ASSERT_EQ(IndexBuildPhaseEnum::kBulkLoad, info.getPhase());
        initResumed(resumed, coll, indexBuildInfo, markResumed(info, 1));
    }

    {
        unittest::ServerParameterGuard loadInterval{
            "primaryDrivenIndexBuildLoadResumeStateWriteIntervalKeys", 1};
        auto acq = acquireForWrite(MODE_IX);
        ASSERT_OK(resumed.dumpInsertsFromBulk(operationContext(), acq));
    }
    EXPECT_EQ(1, storedResumesWithoutProgress());

    auto acq = acquireForWrite(MODE_X);
    CollectionWriter coll(operationContext(), &acq);
    resumed.abortIndexBuild(operationContext(), coll, MultiIndexBlock::kNoopOnCleanUpFn);
}

TEST_F(ResumedPdibResumeCountTest, DrainProgressClearsResumeCount) {
    auto opCtx = operationContext();
    auto acq = acquireExclusive();
    CollectionWriter coll(opCtx, &acq);
    auto indexBuildInfo = makeIndexBuildInfo();
    auto info = stageDrain(coll, indexBuildInfo);

    MultiIndexBlock resumed;
    initResumed(resumed, coll, indexBuildInfo, markResumed(info, 0));
    auto& observer = installResumeStateContainerObserver(opCtx);

    // Neither batch recovers multikey state, so only drain progress can reset the count.
    for (int value : {1, 2}) {
        SCOPED_TRACE(value);
        {
            WriteUnitOfWork wuow(opCtx);
            ASSERT_OK(Helpers::insert(opCtx, coll.get(), BSON("_id" << value << "a" << value)));
            wuow.commit();
        }
        EXPECT_OK(resumed.drainBackgroundWrites(opCtx,
                                                RecoveryUnit::ReadSource::kNoTimestamp,
                                                IndexBuildInterceptor::DrainYieldPolicy::kNoYield,
                                                IndexBuildInterceptor::DrainPhase::kFinal));
        EXPECT_FALSE(storedResumesWithoutProgress());
    }
    EXPECT_EQ(1, observer.countUpdatesForIdent(ident()));
    resumed.abortIndexBuild(opCtx, coll, MultiIndexBlock::kNoopOnCleanUpFn);
}

TEST_F(ResumedPdibResumeCountTest, EmptyDrainKeepsResumeCount) {
    auto opCtx = operationContext();
    auto acq = acquireExclusive();
    CollectionWriter coll(opCtx, &acq);
    auto indexBuildInfo = makeIndexBuildInfo();
    auto info = stageDrain(coll, indexBuildInfo);

    MultiIndexBlock resumed;
    initResumed(resumed, coll, indexBuildInfo, markResumed(info, 1));
    auto& observer = installResumeStateContainerObserver(opCtx);
    EXPECT_OK(resumed.drainBackgroundWrites(opCtx,
                                            RecoveryUnit::ReadSource::kNoTimestamp,
                                            IndexBuildInterceptor::DrainYieldPolicy::kNoYield,
                                            IndexBuildInterceptor::DrainPhase::kFinal));

    EXPECT_EQ(1, storedResumesWithoutProgress());
    EXPECT_EQ(0, observer.countUpdatesForIdent(ident()));
    resumed.abortIndexBuild(opCtx, coll, MultiIndexBlock::kNoopOnCleanUpFn);
}

TEST_F(ResumedPdibResumeCountTest, MultikeyResumeStateWriteClearsResumeCount) {
    auto opCtx = operationContext();
    auto acq = acquireExclusive();
    CollectionWriter coll(opCtx, &acq);
    auto indexBuildInfo = makeIndexBuildInfo();

    insertDocs(coll, 0, 1);
    auto info = runFirstBuild(coll, indexBuildInfo, [&](MultiIndexBlock& indexer) {
        ASSERT_OK(indexer.insertAllDocumentsInCollection(opCtx, getNSS()));
        drain(indexer);
    });
    ASSERT_EQ(IndexBuildPhaseEnum::kDrainWrites, info.getPhase());

    MultiIndexBlock resumed;
    initResumed(resumed, coll, indexBuildInfo, markResumed(info, 0));
    {
        WriteUnitOfWork wuow(opCtx);
        ASSERT_OK(
            Helpers::insert(opCtx, coll.get(), BSON("_id" << 1 << "a" << BSON_ARRAY(1 << 2))));
        wuow.commit();
    }

    auto entry = coll->getIndexCatalog()->findIndexByName(
        opCtx, "a_1", IndexCatalog::InclusionPolicy::kUnfinished);
    ASSERT_TRUE(entry);
    entry->indexBuildInterceptor()->getSkippedRecordTracker().record(
        opCtx, coll.get(), RecordId{2});

    // Retrying the skipped record persists multikey resume state. That write should clear the
    // resume count.
    ASSERT_OK(resumed.retrySkippedRecords(opCtx, coll.get()));
    EXPECT_FALSE(storedResumesWithoutProgress());
    EXPECT_TRUE(readResumeInfo().getIndexes()[0].getIsMultikey());
    resumed.abortIndexBuild(opCtx, coll, MultiIndexBlock::kNoopOnCleanUpFn);
}

TEST_F(ResumedPdibResumeCountTest, LoadToDrainPhaseChangeClearsResumeCount) {
    // Moving from load to drain clears the resume count, even when neither phase persists anything
    // else.
    auto prevMemLimitMB = maxIndexBuildMemoryUsageMegabytes.swap(1);
    ON_BLOCK_EXIT([prevMemLimitMB] { maxIndexBuildMemoryUsageMegabytes.store(prevMemLimitMB); });
    auto indexBuildInfo = makeIndexBuildInfo();

    MultiIndexBlock resumed;
    {
        auto acq = acquireForWrite(MODE_X);
        CollectionWriter coll(operationContext(), &acq);
        insertDocs(coll, 0, 20);
        auto info = runFirstBuild(coll, indexBuildInfo, [&](MultiIndexBlock& indexer) {
            ASSERT_OK(indexer.insertAllDocumentsInCollection(operationContext(), getNSS()));
        });
        ASSERT_EQ(IndexBuildPhaseEnum::kBulkLoad, info.getPhase());
        initResumed(resumed, coll, indexBuildInfo, markResumed(info, 1));
    }

    {
        auto acq = acquireForWrite(MODE_IX);
        ASSERT_OK(resumed.dumpInsertsFromBulk(operationContext(), acq));
    }
    ASSERT_EQ(1, storedResumesWithoutProgress());
    auto acq = acquireForWrite(MODE_X);
    drain(resumed);
    EXPECT_EQ(IndexBuildPhaseEnum::kDrainWrites, readResumeInfo().getPhase());
    EXPECT_FALSE(storedResumesWithoutProgress());

    CollectionWriter coll(operationContext(), &acq);
    resumed.abortIndexBuild(operationContext(), coll, MultiIndexBlock::kNoopOnCleanUpFn);
}

// Setup for a primary-driven (kReplicate) build: assigns a build UUID, flips the container-write
// behavior, inserts one document into the collection (so the scan doesn't short-circuit on
// emptiness), constructs a single-spec IndexBuildInfo, runs init and the collection scan so
// index.bulk is populated for _constructStateObject. Caller still owns the CollectionAcquisition /
// CollectionWriter and the feature-flag scope.
KReplicateBuildHandle setUpKReplicatePrimaryDrivenBuild(OperationContext* opCtx,
                                                        MultiIndexBlock* indexer,
                                                        CollectionAcquisition& acq,
                                                        CollectionWriter& coll,
                                                        const NamespaceString& nss) {
    const auto buildUUID = UUID::gen();
    indexer->setBuildUUID(buildUUID);
    indexer->setIndexBuildMethod(IndexBuildMethodEnum::kPrimaryDriven);
    indexer->setContainerWriteBehavior(ContainerWriteBehavior::kReplicate);
    indexer->setIsResumable(true);

    {
        WriteUnitOfWork wuow(opCtx);
        ASSERT_OK(Helpers::insert(opCtx, coll.get(), BSON("_id" << 0 << "a" << 1)));
        wuow.commit();
    }

    auto* storageEngine = opCtx->getServiceContext()->getStorageEngine();
    auto indexBuildInfo =
        IndexBuildInfo(BSON("key" << BSON("a" << 1) << "name"
                                  << "a_1"
                                  << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                       "index-1",
                       *storageEngine);

    ASSERT_OK(indexer->init(opCtx,
                            coll,
                            {indexBuildInfo},
                            MultiIndexBlock::kNoopOnInitFn,
                            MultiIndexBlock::InitMode::SteadyState,
                            boost::none));
    ASSERT_OK(indexer->insertAllDocumentsInCollection(opCtx, nss));

    return {buildUUID, std::move(indexBuildInfo), ident::generateNewIndexBuildIdent(buildUUID)};
}

TEST_F(MultiIndexBlockTest, CommitToleratesKeysAlreadyInContainer) {
    unittest::ServerParameterGuard ffContainerWrites{"featureFlagContainerWrites", true};
    unittest::ServerParameterGuard ffPDIB{"featureFlagPrimaryDrivenIndexBuilds", true};
    unittest::ServerParameterGuard ffResumable{"featureFlagResumablePrimaryDrivenIndexBuilds",
                                               true};

    promoteMockReplCoordToPrimary(getServiceContext());
    static_cast<repl::ReplicationCoordinatorMock*>(
        repl::ReplicationCoordinator::get(getServiceContext()))
        ->alwaysAllowWrites(true);

    auto& observer = installResumeStateContainerObserver(operationContext());

    auto indexer = getIndexer();
    indexer->setBuildUUID(UUID::gen());
    indexer->setIndexBuildMethod(IndexBuildMethodEnum::kPrimaryDriven);
    indexer->setContainerWriteBehavior(ContainerWriteBehavior::kReplicate);
    indexer->setIsResumable(true);

    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);
    CollectionWriter coll(operationContext(), &acq);

    {
        WriteUnitOfWork wuow{operationContext()};
        ASSERT_OK(Helpers::insert(operationContext(), coll.get(), BSON("_id" << 0 << "a" << 1)));
        wuow.commit();
    }

    auto* storageEngine = operationContext()->getServiceContext()->getStorageEngine();
    auto indexBuildInfo =
        IndexBuildInfo(BSON("key" << BSON("a" << 1) << "name"
                                  << "a_1"
                                  << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                       "index-1",
                       *storageEngine);

    ASSERT_OK(indexer->init(operationContext(),
                            coll,
                            {indexBuildInfo},
                            MultiIndexBlock::kNoopOnInitFn,
                            MultiIndexBlock::InitMode::SteadyState,
                            boost::none));
    ASSERT_OK(indexer->insertAllDocumentsInCollection(operationContext(), getNSS()));

    auto* indexEntry = coll.get()->getIndexCatalog()->findIndexByName(
        operationContext(), "a_1", IndexCatalog::InclusionPolicy::kUnfinished);
    ASSERT(indexEntry);
    auto* iam = indexEntry->accessMethod()->asSortedData();
    ASSERT(iam);

    auto record = coll.get()->getCursor(operationContext())->next();
    ASSERT(record);
    auto recordId = record->id;

    auto& containerPool = PreallocatedContainerPool::get(operationContext());
    SharedBufferFragmentBuilder pooledBuilder{1024};
    KeyStringSet keys;
    KeyStringSet multikeyMetadataKeys;
    auto multikeyPaths = containerPool.multikeyPaths();
    iam->getKeys(operationContext(),
                 coll.get(),
                 indexEntry,
                 pooledBuilder,
                 BSON("_id" << 0 << "a" << 1),
                 InsertDeleteOptions::ConstraintEnforcementMode::kEnforceConstraints,
                 SortedDataIndexAccessMethod::GetKeysContext::kAddingKeys,
                 &keys,
                 &multikeyMetadataKeys,
                 multikeyPaths.get(),
                 /*maxKeyBytes=*/0,
                 recordId);
    ASSERT_EQ(keys.size(), 1);

    {
        WriteUnitOfWork wuow{operationContext()};
        ASSERT_OK(container_write::insert(operationContext(),
                                          *shard_role_details::getRecoveryUnit(operationContext()),
                                          iam->getSortedDataInterface()->getContainer(),
                                          keys.begin()->getView(),
                                          keys.begin()->getTypeBitsView(),
                                          boost::none,
                                          container_write::NonexistentKeyGuarantee{}));
        wuow.commit();
    }

    auto insertsBefore = observer.countInsertsForIdent(indexBuildInfo.indexIdent);
    EXPECT_GT(insertsBefore, 0);

    {
        WriteUnitOfWork wuow{operationContext()};
        ASSERT_OK(indexer->commit(operationContext(),
                                  coll.getWritableCollection(operationContext()),
                                  MultiIndexBlock::kNoopOnCreateEachFn,
                                  MultiIndexBlock::kNoopOnCommitFn));
        wuow.commit();
    }

    // The commit should have skipped the key that was previously inserted.
    EXPECT_EQ(observer.countInsertsForIdent(indexBuildInfo.indexIdent), insertsBefore);
}

// When the build is hybrid (kDoNotReplicate), persistResumeState must not go through the
// container-write path even if the resumable PDIB feature flag is on.
TEST_F(MultiIndexBlockTest, HybridBuildDoesNotUseContainerWrites) {
    unittest::ServerParameterGuard ffContainerWrites{"featureFlagContainerWrites", true};
    unittest::ServerParameterGuard ffPDIB{"featureFlagPrimaryDrivenIndexBuilds", true};
    unittest::ServerParameterGuard ffResumable{"featureFlagResumablePrimaryDrivenIndexBuilds",
                                               true};

    promoteMockReplCoordToPrimary(getServiceContext());
    auto& observer = installResumeStateContainerObserver(operationContext());

    auto indexer = getIndexer();
    const auto buildUUID = UUID::gen();
    indexer->setBuildUUID(buildUUID);
    indexer->setIsResumable(true);
    // No setContainerWriteBehavior — defaults to kDoNotReplicate (hybrid).

    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);
    CollectionWriter coll(operationContext(), &acq);

    auto* storageEngine = operationContext()->getServiceContext()->getStorageEngine();
    auto indexBuildInfo =
        IndexBuildInfo(BSON("key" << BSON("a" << 1) << "name"
                                  << "a_1"
                                  << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                       "index-1",
                       *storageEngine);

    ASSERT_OK(indexer->init(operationContext(),
                            coll,
                            {indexBuildInfo},
                            MultiIndexBlock::kNoopOnInitFn,
                            MultiIndexBlock::InitMode::SteadyState,
                            boost::none));

    indexer->persistResumeState(operationContext(), coll.get());

    // Hybrid builds use the regular RecordStore path, so the OpObserver sees no container ops.
    EXPECT_EQ(0U, observer.inserts.size());

    indexer->abortIndexBuild(operationContext(), coll, MultiIndexBlock::kNoopOnCleanUpFn);
}

TEST_F(MultiIndexBlockTest, WriteStateToContainerOnSpillWhenResumable) {
    unittest::ServerParameterGuard ffContainerWrites{"featureFlagContainerWrites", true};
    unittest::ServerParameterGuard ffPDIB{"featureFlagPrimaryDrivenIndexBuilds", true};
    unittest::ServerParameterGuard ffResumable{"featureFlagResumablePrimaryDrivenIndexBuilds",
                                               true};

    // Lower the per-build memory limit to 1 MB.
    auto prevMemLimitMB = maxIndexBuildMemoryUsageMegabytes.swap(1);
    ON_BLOCK_EXIT([prevMemLimitMB] { maxIndexBuildMemoryUsageMegabytes.store(prevMemLimitMB); });

    promoteMockReplCoordToPrimary(getServiceContext());
    auto& observer = installResumeStateContainerObserver(operationContext());

    auto& indexer = *getIndexer();
    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);
    CollectionWriter coll(operationContext(), &acq);

    auto buildUUID = UUID::gen();
    indexer.setBuildUUID(buildUUID);
    indexer.setIndexBuildMethod(IndexBuildMethodEnum::kPrimaryDriven);
    indexer.setContainerWriteBehavior(ContainerWriteBehavior::kReplicate);
    indexer.setIsResumable(true);

    // Insert enough indexable data to trigger multiple spills against the 1 MB limit. 60 documents
    // with 64 KB strings (~3.84 MB total) guarantees at least 3 spills, exercising both the
    // initial insert and the subsequent update path in _writeStateToContainer().
    WriteUnitOfWork wuow(operationContext());
    std::string val(64 * 1024, 'a');
    for (auto i = 0; i < 60; ++i) {
        ASSERT_OK(Helpers::insert(operationContext(), coll.get(), BSON("_id" << i << "a" << val)));
    }
    wuow.commit();

    auto& engine = *operationContext()->getServiceContext()->getStorageEngine();
    auto indexBuildInfo =
        IndexBuildInfo(BSON("key" << BSON("a" << 1) << "name"
                                  << "a_1"
                                  << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                       "index-1",
                       engine);

    ASSERT_OK(indexer.init(operationContext(),
                           coll,
                           {indexBuildInfo},
                           MultiIndexBlock::kNoopOnInitFn,
                           MultiIndexBlock::InitMode::SteadyState,
                           boost::none));

    auto indexBuildIdent = ident::generateNewIndexBuildIdent(buildUUID);
    EXPECT_TRUE(engine.getEngine()->hasIdent(
        *shard_role_details::getRecoveryUnit(operationContext()), indexBuildIdent));

    // Insert the data into the sorter. The first spill will trigger one insert per record in the
    // index build table, and subsequent spills will trigger updates to the same keys.
    ASSERT_OK(indexer.insertAllDocumentsInCollection(operationContext(), getNSS()));
    EXPECT_EQ(observer.countInsertsForIdent(indexBuildIdent), 2);
    EXPECT_GE(observer.countUpdatesForIdent(indexBuildIdent), 2);

    shard_role_details::getRecoveryUnit(operationContext())->abandonSnapshot();
    auto resumeInfo =
        index_builds::readAndParseResumeIndexInfo(&engine, operationContext(), indexBuildIdent);
    ASSERT_TRUE(resumeInfo.has_value());
    EXPECT_EQ(resumeInfo->getBuildUUID(), buildUUID);
    EXPECT_EQ(resumeInfo->getCollectionUUID(), coll->uuid());
    ASSERT_EQ(resumeInfo->getIndexes().size(), 1);
    EXPECT_EQ(resumeInfo->getIndexes()[0].getSpec()["name"].String(), "a_1");

    indexer.abortIndexBuild(operationContext(), coll, MultiIndexBlock::kNoopOnCleanUpFn);
}

TEST_F(MultiIndexBlockTest, OnSpillCallbackSeesLatestRecordIdAndKeyCount) {
    unittest::ServerParameterGuard ffContainerWrites{"featureFlagContainerWrites", true};
    unittest::ServerParameterGuard ffPDIB{"featureFlagPrimaryDrivenIndexBuilds", true};
    unittest::ServerParameterGuard ffResumable{"featureFlagResumablePrimaryDrivenIndexBuilds",
                                               true};

    auto prevMemLimitMB = maxIndexBuildMemoryUsageMegabytes.swap(1);
    ON_BLOCK_EXIT([prevMemLimitMB] { maxIndexBuildMemoryUsageMegabytes.store(prevMemLimitMB); });

    promoteMockReplCoordToPrimary(getServiceContext());

    auto& indexer = *getIndexer();
    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);
    CollectionWriter coll(operationContext(), &acq);

    auto buildUUID = UUID::gen();
    indexer.setBuildUUID(buildUUID);
    indexer.setIndexBuildMethod(IndexBuildMethodEnum::kPrimaryDriven);
    indexer.setContainerWriteBehavior(ContainerWriteBehavior::kReplicate);
    indexer.setIsResumable(true);

    {
        WriteUnitOfWork wuow{operationContext()};
        std::string val(2 * 1024 * 1024, 'a');
        ASSERT_OK(Helpers::insert(operationContext(), coll.get(), BSON("_id" << 0 << "a" << val)));
        wuow.commit();
    }

    auto& engine = *operationContext()->getServiceContext()->getStorageEngine();
    auto indexBuildInfo =
        IndexBuildInfo(BSON("key" << BSON("a" << 1) << "name"
                                  << "a_1"
                                  << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                       "index-1",
                       engine);

    ASSERT_OK(indexer.init(operationContext(),
                           coll,
                           {indexBuildInfo},
                           MultiIndexBlock::kNoopOnInitFn,
                           MultiIndexBlock::InitMode::SteadyState,
                           boost::none));

    ASSERT_OK(indexer.insertAllDocumentsInCollection(operationContext(), getNSS()));

    shard_role_details::getRecoveryUnit(operationContext())->abandonSnapshot();
    auto resumeInfo = index_builds::readAndParseResumeIndexInfo(
        &engine, operationContext(), ident::generateNewIndexBuildIdent(buildUUID));
    ASSERT_TRUE(resumeInfo);
    EXPECT_EQ(resumeInfo->getPhase(), IndexBuildPhaseEnum::kBulkLoad);

    ASSERT_EQ(resumeInfo->getIndexes().size(), 1);
    ASSERT_TRUE(resumeInfo->getIndexes()[0].getNumKeys());
    EXPECT_EQ(*resumeInfo->getIndexes()[0].getNumKeys(), 1);

    indexer.abortIndexBuild(operationContext(), coll, MultiIndexBlock::kNoopOnCleanUpFn);
}

TEST_F(MultiIndexBlockTest, SpillPersistsMultikeyStateOfTheDocumentItCheckpoints) {
    unittest::ServerParameterGuard ffContainerWrites{"featureFlagContainerWrites", true};
    unittest::ServerParameterGuard ffPDIB{"featureFlagPrimaryDrivenIndexBuilds", true};
    unittest::ServerParameterGuard ffResumable{"featureFlagResumablePrimaryDrivenIndexBuilds",
                                               true};

    // 40 keys of ~64 KB is ~2.5 MB of key data against the 1 MB budget below.
    constexpr int kKeysPerDocument = 40;
    constexpr size_t kElementSizeBytes = 64 * 1024;

    auto prevMemLimitMB = maxIndexBuildMemoryUsageMegabytes.swap(1);
    ON_BLOCK_EXIT([prevMemLimitMB] { maxIndexBuildMemoryUsageMegabytes.store(prevMemLimitMB); });

    promoteMockReplCoordToPrimary(getServiceContext());

    auto& indexer = *getIndexer();
    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);
    CollectionWriter coll{operationContext(), &acq};

    auto buildUUID = UUID::gen();
    indexer.setBuildUUID(buildUUID);
    indexer.setIndexBuildMethod(IndexBuildMethodEnum::kPrimaryDriven);
    indexer.setContainerWriteBehavior(ContainerWriteBehavior::kReplicate);
    indexer.setIsResumable(true);

    // The document is multikey and is the first the build sees, so nothing else can have marked the
    // index multikey by the time it spills.
    {
        WriteUnitOfWork wuow{operationContext()};
        BSONArrayBuilder arr;
        for (int i = 0; i < kKeysPerDocument; ++i) {
            arr.append(std::to_string(i) + std::string(kElementSizeBytes, 'a'));
        }
        ASSERT_OK(
            Helpers::insert(operationContext(), coll.get(), BSON("_id" << 0 << "a" << arr.arr())));
        wuow.commit();
    }

    auto& engine = *operationContext()->getServiceContext()->getStorageEngine();
    auto indexBuildInfo =
        IndexBuildInfo(BSON("key" << BSON("a" << 1) << "name"
                                  << "a_1"
                                  << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                       "index-1",
                       engine);

    ASSERT_OK(indexer.init(operationContext(),
                           coll,
                           {indexBuildInfo},
                           MultiIndexBlock::kNoopOnInitFn,
                           MultiIndexBlock::InitMode::SteadyState,
                           boost::none));

    ASSERT_OK(indexer.insertAllDocumentsInCollection(operationContext(), getNSS()));

    shard_role_details::getRecoveryUnit(operationContext())->abandonSnapshot();
    auto resumeInfo = index_builds::readAndParseResumeIndexInfo(
        &engine, operationContext(), ident::generateNewIndexBuildIdent(buildUUID));
    ASSERT_TRUE(resumeInfo);
    ASSERT_EQ(resumeInfo->getIndexes().size(), 1);
    auto& indexState = resumeInfo->getIndexes()[0];

    // The document was spilled, and the state that says so also says the index is multikey.
    ASSERT_TRUE(indexState.getLastSpilledRecordId());
    EXPECT_EQ(indexState.getLastSpilledRecordId()->getLong(), 1);
    EXPECT_TRUE(indexState.getIsMultikey());

    indexer.abortIndexBuild(operationContext(), coll, MultiIndexBlock::kNoopOnCleanUpFn);
}

// A single document generating more key data than the sorter's memory budget must still be spilled
// as one unit.
TEST_F(MultiIndexBlockTest, SpillDoesNotSplitOneDocumentsKeys) {
    unittest::ServerParameterGuard ffContainerWrites{"featureFlagContainerWrites", true};
    unittest::ServerParameterGuard ffPDIB{"featureFlagPrimaryDrivenIndexBuilds", true};
    unittest::ServerParameterGuard ffResumable{"featureFlagResumablePrimaryDrivenIndexBuilds",
                                               true};

    // 40 keys of ~64 KB each is ~2.5 MB of key data, well past the 1 MB budget below, so the
    // sorter wants to spill part-way through this one document's keys.
    constexpr int keysPerDocument = 40;
    constexpr size_t elementSizeBytes = 64 * 1024;

    auto prevMemLimitMB = maxIndexBuildMemoryUsageMegabytes.swap(1);
    ON_BLOCK_EXIT([prevMemLimitMB] { maxIndexBuildMemoryUsageMegabytes.store(prevMemLimitMB); });

    promoteMockReplCoordToPrimary(getServiceContext());

    auto& indexer = *getIndexer();
    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);
    CollectionWriter coll{operationContext(), &acq};

    auto buildUUID = UUID::gen();
    indexer.setBuildUUID(buildUUID);
    indexer.setIndexBuildMethod(IndexBuildMethodEnum::kPrimaryDriven);
    indexer.setContainerWriteBehavior(ContainerWriteBehavior::kReplicate);
    indexer.setIsResumable(true);

    {
        WriteUnitOfWork wuow{operationContext()};
        BSONArrayBuilder arr;
        for (int i = 0; i < keysPerDocument; ++i) {
            // Distinct per element, so the document generates exactly kKeysPerDocument keys.
            arr.append(std::to_string(i) + std::string(elementSizeBytes, 'a'));
        }
        ASSERT_OK(
            Helpers::insert(operationContext(), coll.get(), BSON("_id" << 0 << "a" << arr.arr())));
        wuow.commit();
    }

    auto& engine = *operationContext()->getServiceContext()->getStorageEngine();
    auto indexBuildInfo =
        IndexBuildInfo(BSON("key" << BSON("a" << 1) << "name"
                                  << "a_1"
                                  << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                       "index-1",
                       engine);

    ASSERT_OK(indexer.init(operationContext(),
                           coll,
                           {indexBuildInfo},
                           MultiIndexBlock::kNoopOnInitFn,
                           MultiIndexBlock::InitMode::SteadyState,
                           boost::none));

    ASSERT_OK(indexer.insertAllDocumentsInCollection(operationContext(), getNSS()));

    shard_role_details::getRecoveryUnit(operationContext())->abandonSnapshot();
    auto resumeInfo = index_builds::readAndParseResumeIndexInfo(
        &engine, operationContext(), ident::generateNewIndexBuildIdent(buildUUID));
    ASSERT_TRUE(resumeInfo);
    ASSERT_EQ(resumeInfo->getIndexes().size(), 1);
    auto& indexState = resumeInfo->getIndexes()[0];

    // One spill, holding every key of the document -- not one spill part-way through them.
    ASSERT_TRUE(indexState.getRanges());
    EXPECT_EQ(indexState.getRanges()->size(), 1);
    ASSERT_TRUE(indexState.getNumKeys());
    EXPECT_EQ(*indexState.getNumKeys(), keysPerDocument);

    // The spilled position covers the whole document.
    ASSERT_TRUE(indexState.getLastSpilledRecordId());
    EXPECT_EQ(indexState.getLastSpilledRecordId()->getLong(), 1);

    indexer.abortIndexBuild(operationContext(), coll, MultiIndexBlock::kNoopOnCleanUpFn);
}

TEST_F(MultiIndexBlockTest, OnSpillRecordsLastSpilledRecordId) {
    unittest::ServerParameterGuard ffContainerWrites{"featureFlagContainerWrites", true};
    unittest::ServerParameterGuard ffPDIB{"featureFlagPrimaryDrivenIndexBuilds", true};
    unittest::ServerParameterGuard ffResumable{"featureFlagResumablePrimaryDrivenIndexBuilds",
                                               true};

    auto prevMemLimitMB = maxIndexBuildMemoryUsageMegabytes.swap(1);
    ON_BLOCK_EXIT([prevMemLimitMB] { maxIndexBuildMemoryUsageMegabytes.store(prevMemLimitMB); });

    promoteMockReplCoordToPrimary(getServiceContext());

    auto& indexer = *getIndexer();
    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);
    CollectionWriter coll{operationContext(), &acq};

    auto buildUUID = UUID::gen();
    indexer.setBuildUUID(buildUUID);
    indexer.setIndexBuildMethod(IndexBuildMethodEnum::kPrimaryDriven);
    indexer.setContainerWriteBehavior(ContainerWriteBehavior::kReplicate);
    indexer.setIsResumable(true);

    WriteUnitOfWork wuow{operationContext()};
    std::string val(64 * 1024, 'a');
    auto numDocs = 20;
    for (auto i = 0; i < numDocs; ++i) {
        ASSERT_OK(Helpers::insert(operationContext(), coll.get(), BSON("_id" << i << "a" << val)));
    }
    wuow.commit();

    auto& engine = *operationContext()->getServiceContext()->getStorageEngine();
    auto indexBuildInfo =
        IndexBuildInfo(BSON("key" << BSON("a" << 1) << "name"
                                  << "a_1"
                                  << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                       "index-1",
                       engine);

    ASSERT_OK(indexer.init(operationContext(),
                           coll,
                           {indexBuildInfo},
                           MultiIndexBlock::kNoopOnInitFn,
                           MultiIndexBlock::InitMode::SteadyState,
                           boost::none));

    ASSERT_OK(indexer.insertAllDocumentsInCollection(operationContext(), getNSS()));

    shard_role_details::getRecoveryUnit(operationContext())->abandonSnapshot();
    auto resumeInfo = index_builds::readAndParseResumeIndexInfo(
        &engine, operationContext(), ident::generateNewIndexBuildIdent(buildUUID));
    ASSERT_TRUE(resumeInfo);
    EXPECT_EQ(resumeInfo->getPhase(), IndexBuildPhaseEnum::kBulkLoad);

    ASSERT_EQ(resumeInfo->getIndexes().size(), 1);
    auto lastSpilledRecordId = resumeInfo->getIndexes()[0].getLastSpilledRecordId();
    ASSERT_TRUE(lastSpilledRecordId);
    // The most recent spill captures whatever _lastRecordIdInserted held at that moment, bounded
    // by the collection's RecordId range.
    EXPECT_GT(lastSpilledRecordId->getLong(), 0);
    EXPECT_LE(lastSpilledRecordId->getLong(), numDocs);

    indexer.abortIndexBuild(operationContext(), coll, MultiIndexBlock::kNoopOnCleanUpFn);
}

// Every index in a build sorts into its own sorter and so spills at its own pace. Each one must
// still keep a document's keys together, so a build where all three indexes overflow on the same
// document persists one whole-document range per index.
TEST_F(MultiIndexBlockTest, SpillDoesNotSplitOneDocumentsKeysForMultipleIndexes) {
    unittest::ServerParameterGuard ffContainerWrites{"featureFlagContainerWrites", true};
    unittest::ServerParameterGuard ffPDIB{"featureFlagPrimaryDrivenIndexBuilds", true};
    unittest::ServerParameterGuard ffResumable{"featureFlagResumablePrimaryDrivenIndexBuilds",
                                               true};

    // The 1 MB budget below is split across the three indexes, so each sorter gets ~349 KB. Each
    // field contributes 20 keys of ~32 KB (~640 KB), overflowing every one of them.
    constexpr int kKeysPerDocument = 20;
    constexpr size_t kElementSizeBytes = 32 * 1024;

    auto prevMemLimitMB = maxIndexBuildMemoryUsageMegabytes.swap(1);
    ON_BLOCK_EXIT([prevMemLimitMB] { maxIndexBuildMemoryUsageMegabytes.store(prevMemLimitMB); });

    promoteMockReplCoordToPrimary(getServiceContext());

    auto& indexer = *getIndexer();
    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);
    CollectionWriter coll{operationContext(), &acq};

    auto buildUUID = UUID::gen();
    indexer.setBuildUUID(buildUUID);
    indexer.setIndexBuildMethod(IndexBuildMethodEnum::kPrimaryDriven);
    indexer.setContainerWriteBehavior(ContainerWriteBehavior::kReplicate);
    indexer.setIsResumable(true);

    {
        WriteUnitOfWork wuow{operationContext()};
        auto makeArray = [&](std::string_view field) {
            BSONArrayBuilder arr;
            for (int i = 0; i < kKeysPerDocument; ++i) {
                arr.append(std::string(field) + std::to_string(i) +
                           std::string(kElementSizeBytes, 'a'));
            }
            return arr.arr();
        };
        ASSERT_OK(Helpers::insert(operationContext(),
                                  coll.get(),
                                  BSON("_id" << 0 << "a" << makeArray("a") << "b" << makeArray("b")
                                             << "c" << makeArray("c"))));
        wuow.commit();
    }

    auto& engine = *operationContext()->getServiceContext()->getStorageEngine();
    auto makeInfo = [&](std::string_view field, std::string_view ident) {
        return IndexBuildInfo(BSON("key" << BSON(field << 1) << "name"
                                         << (std::string(field) + "_1") << "v"
                                         << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                              std::string(ident),
                              engine);
    };
    std::vector<IndexBuildInfo> infos{
        makeInfo("a", "index-1"), makeInfo("b", "index-2"), makeInfo("c", "index-3")};

    ASSERT_OK(indexer.init(operationContext(),
                           coll,
                           infos,
                           MultiIndexBlock::kNoopOnInitFn,
                           MultiIndexBlock::InitMode::SteadyState,
                           boost::none));

    ASSERT_OK(indexer.insertAllDocumentsInCollection(operationContext(), getNSS()));

    shard_role_details::getRecoveryUnit(operationContext())->abandonSnapshot();
    auto resumeInfo = index_builds::readAndParseResumeIndexInfo(
        &engine, operationContext(), ident::generateNewIndexBuildIdent(buildUUID));
    ASSERT_TRUE(resumeInfo);
    ASSERT_EQ(resumeInfo->getIndexes().size(), infos.size());

    for (auto&& indexState : resumeInfo->getIndexes()) {
        const auto indexName = indexState.getSpec()["name"].String();

        // One spill per index, holding all of that index's keys for the document.
        ASSERT_TRUE(indexState.getRanges()) << indexName;
        EXPECT_EQ(indexState.getRanges()->size(), 1) << indexName;
        ASSERT_TRUE(indexState.getNumKeys()) << indexName;
        EXPECT_EQ(*indexState.getNumKeys(), kKeysPerDocument) << indexName;

        // And each index's spilled position covers the whole document.
        ASSERT_TRUE(indexState.getLastSpilledRecordId()) << indexName;
        EXPECT_EQ(indexState.getLastSpilledRecordId()->getLong(), 1) << indexName;
    }

    indexer.abortIndexBuild(operationContext(), coll, MultiIndexBlock::kNoopOnCleanUpFn);
}

TEST_F(MultiIndexBlockTest, LoadingMultipleSpilledIndexesInsertsAllKeys) {
    unittest::ServerParameterGuard ffContainerWrites{"featureFlagContainerWrites", true};
    unittest::ServerParameterGuard ffPDIB{"featureFlagPrimaryDrivenIndexBuilds", true};
    unittest::ServerParameterGuard ffResumable{"featureFlagResumablePrimaryDrivenIndexBuilds",
                                               true};

    // The 1 MB budget below is split across the three indexes, so each sorter gets ~349 KB. Each
    // document contributes 4 keys of ~32 KB per index, so every index spills several ranges.
    constexpr int kNumDocuments = 12;
    constexpr int kKeysPerDocument = 4;
    constexpr size_t kElementSizeBytes = 32 * 1024;

    auto prevMemLimitMB = maxIndexBuildMemoryUsageMegabytes.swap(1);
    ON_BLOCK_EXIT([prevMemLimitMB] { maxIndexBuildMemoryUsageMegabytes.store(prevMemLimitMB); });

    promoteMockReplCoordToPrimary(getServiceContext());

    auto& indexer = *getIndexer();
    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);
    CollectionWriter coll{operationContext(), &acq};

    auto buildUUID = UUID::gen();
    indexer.setBuildUUID(buildUUID);
    indexer.setIndexBuildMethod(IndexBuildMethodEnum::kPrimaryDriven);
    indexer.setContainerWriteBehavior(ContainerWriteBehavior::kReplicate);
    indexer.setIsResumable(true);

    for (int doc = 0; doc < kNumDocuments; ++doc) {
        auto makeArray = [&](std::string_view field) {
            BSONArrayBuilder arr;
            for (int i = 0; i < kKeysPerDocument; ++i) {
                arr.append(
                    fmt::format("{}{}_{}{}", field, doc, i, std::string(kElementSizeBytes, 'a')));
            }
            return arr.arr();
        };
        WriteUnitOfWork wuow{operationContext()};
        ASSERT_OK(Helpers::insert(operationContext(),
                                  coll.get(),
                                  BSON("_id" << doc << "a" << makeArray("a") << "b"
                                             << makeArray("b") << "c" << makeArray("c"))));
        wuow.commit();
    }

    auto& engine = *operationContext()->getServiceContext()->getStorageEngine();
    auto makeInfo = [&](std::string_view field, std::string_view ident) {
        return IndexBuildInfo(BSON("key" << BSON(field << 1) << "name"
                                         << (std::string(field) + "_1") << "v"
                                         << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                              std::string(ident),
                              engine);
    };
    std::vector<IndexBuildInfo> infos{
        makeInfo("a", "index-1"), makeInfo("b", "index-2"), makeInfo("c", "index-3")};

    ASSERT_OK(indexer.init(operationContext(),
                           coll,
                           infos,
                           MultiIndexBlock::kNoopOnInitFn,
                           MultiIndexBlock::InitMode::SteadyState,
                           boost::none));

    ASSERT_OK(indexer.insertAllDocumentsInCollection(operationContext(), getNSS()));

    auto& ru = *shard_role_details::getRecoveryUnit(operationContext());
    ru.abandonSnapshot();
    auto resumeInfo = index_builds::readAndParseResumeIndexInfo(
        &engine, operationContext(), ident::generateNewIndexBuildIdent(buildUUID));
    ASSERT_TRUE(resumeInfo);
    EXPECT_EQ(resumeInfo->getIndexes().size(), infos.size());
    for (auto&& indexState : resumeInfo->getIndexes()) {
        ASSERT_TRUE(indexState.getRanges());
        EXPECT_GT(indexState.getRanges()->size(), 1U) << indexState.getSpec()["name"].String();
    }

    for (auto&& info : infos) {
        const auto indexName = info.spec["name"].String();
        auto* entry = coll.get()->getIndexCatalog()->findIndexByName(
            operationContext(), indexName, IndexCatalog::InclusionPolicy::kUnfinished);
        ASSERT(entry) << indexName;
        EXPECT_EQ(entry->accessMethod()->asSortedData()->getSortedDataInterface()->numEntries(
                      operationContext(), ru),
                  kNumDocuments * kKeysPerDocument)
            << indexName;
    }

    indexer.abortIndexBuild(operationContext(), coll, MultiIndexBlock::kNoopOnCleanUpFn);
}

TEST_F(MultiIndexBlockTest, LoadingMultipleUnspilledIndexesInsertsAllKeys) {
    unittest::ServerParameterGuard ffContainerWrites{"featureFlagContainerWrites", true};
    unittest::ServerParameterGuard ffPDIB{"featureFlagPrimaryDrivenIndexBuilds", true};
    unittest::ServerParameterGuard ffResumable{"featureFlagResumablePrimaryDrivenIndexBuilds",
                                               true};

    constexpr int kNumDocuments = 12;

    promoteMockReplCoordToPrimary(getServiceContext());

    auto& indexer = *getIndexer();
    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);
    CollectionWriter coll{operationContext(), &acq};

    auto buildUUID = UUID::gen();
    indexer.setBuildUUID(buildUUID);
    indexer.setIndexBuildMethod(IndexBuildMethodEnum::kPrimaryDriven);
    indexer.setContainerWriteBehavior(ContainerWriteBehavior::kReplicate);
    indexer.setIsResumable(true);

    for (int doc = 0; doc < kNumDocuments; ++doc) {
        WriteUnitOfWork wuow{operationContext()};
        ASSERT_OK(Helpers::insert(operationContext(),
                                  coll.get(),
                                  BSON("_id" << doc << "a" << doc << "b" << doc << "c" << doc)));
        wuow.commit();
    }

    auto& engine = *operationContext()->getServiceContext()->getStorageEngine();
    auto makeInfo = [&](std::string_view field, std::string_view ident) {
        return IndexBuildInfo(BSON("key" << BSON(field << 1) << "name"
                                         << (std::string(field) + "_1") << "v"
                                         << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                              std::string(ident),
                              engine);
    };
    std::vector<IndexBuildInfo> infos{
        makeInfo("a", "index-1"), makeInfo("b", "index-2"), makeInfo("c", "index-3")};

    ASSERT_OK(indexer.init(operationContext(),
                           coll,
                           infos,
                           MultiIndexBlock::kNoopOnInitFn,
                           MultiIndexBlock::InitMode::SteadyState,
                           boost::none));

    ASSERT_OK(indexer.insertAllDocumentsInCollection(operationContext(), getNSS()));

    auto& ru = *shard_role_details::getRecoveryUnit(operationContext());
    ru.abandonSnapshot();
    auto resumeInfo = index_builds::readAndParseResumeIndexInfo(
        &engine, operationContext(), ident::generateNewIndexBuildIdent(buildUUID));
    ASSERT_TRUE(resumeInfo);
    EXPECT_EQ(resumeInfo->getIndexes().size(), infos.size());
    for (auto&& indexState : resumeInfo->getIndexes()) {
        EXPECT_TRUE(!indexState.getRanges() || indexState.getRanges()->empty())
            << indexState.getSpec()["name"].String();
    }

    for (auto&& info : infos) {
        const auto indexName = info.spec["name"].String();
        auto* entry = coll.get()->getIndexCatalog()->findIndexByName(
            operationContext(), indexName, IndexCatalog::InclusionPolicy::kUnfinished);
        ASSERT(entry) << indexName;
        EXPECT_EQ(entry->accessMethod()->asSortedData()->getSortedDataInterface()->numEntries(
                      operationContext(), ru),
                  kNumDocuments)
            << indexName;
    }

    indexer.abortIndexBuild(operationContext(), coll, MultiIndexBlock::kNoopOnCleanUpFn);
}

TEST_F(MultiIndexBlockTest, OnSpillRecordsLastSpilledRecordIdForMultipleIndexes) {
    unittest::ServerParameterGuard ffContainerWrites{"featureFlagContainerWrites", true};
    unittest::ServerParameterGuard ffPDIB{"featureFlagPrimaryDrivenIndexBuilds", true};
    unittest::ServerParameterGuard ffResumable{"featureFlagResumablePrimaryDrivenIndexBuilds",
                                               true};

    auto prevMemLimitMB = maxIndexBuildMemoryUsageMegabytes.swap(1);
    ON_BLOCK_EXIT([prevMemLimitMB] { maxIndexBuildMemoryUsageMegabytes.store(prevMemLimitMB); });

    promoteMockReplCoordToPrimary(getServiceContext());

    auto& indexer = *getIndexer();
    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);
    CollectionWriter coll{operationContext(), &acq};

    auto buildUUID = UUID::gen();
    indexer.setBuildUUID(buildUUID);
    indexer.setIndexBuildMethod(IndexBuildMethodEnum::kPrimaryDriven);
    indexer.setContainerWriteBehavior(ContainerWriteBehavior::kReplicate);
    indexer.setIsResumable(true);

    WriteUnitOfWork wuow{operationContext()};
    std::string val(64 * 1024, 'a');
    auto numDocs = 20;
    for (auto i = 0; i < numDocs; ++i) {
        ASSERT_OK(Helpers::insert(operationContext(),
                                  coll.get(),
                                  BSON("_id" << i << "a" << val << "b" << val << "c" << val)));
    }
    wuow.commit();

    auto& engine = *operationContext()->getServiceContext()->getStorageEngine();
    auto makeInfo = [&](std::string_view field, std::string_view ident) {
        return IndexBuildInfo(BSON("key" << BSON(field << 1) << "name"
                                         << (std::string(field) + "_1") << "v"
                                         << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                              std::string(ident),
                              engine);
    };
    std::vector<IndexBuildInfo> infos{
        makeInfo("a", "index-1"), makeInfo("b", "index-2"), makeInfo("c", "index-3")};

    ASSERT_OK(indexer.init(operationContext(),
                           coll,
                           infos,
                           MultiIndexBlock::kNoopOnInitFn,
                           MultiIndexBlock::InitMode::SteadyState,
                           boost::none));

    ASSERT_OK(indexer.insertAllDocumentsInCollection(operationContext(), getNSS()));

    shard_role_details::getRecoveryUnit(operationContext())->abandonSnapshot();
    auto resumeInfo = index_builds::readAndParseResumeIndexInfo(
        &engine, operationContext(), ident::generateNewIndexBuildIdent(buildUUID));
    ASSERT_TRUE(resumeInfo);
    EXPECT_EQ(resumeInfo->getPhase(), IndexBuildPhaseEnum::kBulkLoad);

    // Each index's onSpill callback writes the same `_lastRecordIdInserted` into its
    // `lastSpilledRecordId`. Verify every index recorded a value and that they all agree
    // (using the first index's value as the shared reference).
    EXPECT_EQ(resumeInfo->getIndexes().size(), infos.size());
    boost::optional<RecordId> firstLastSpilled;
    for (auto&& indexInfo : resumeInfo->getIndexes()) {
        auto lastSpilledRecordId = indexInfo.getLastSpilledRecordId();
        ASSERT_TRUE(lastSpilledRecordId);
        if (!firstLastSpilled) {
            firstLastSpilled = lastSpilledRecordId;
        }
        EXPECT_EQ(lastSpilledRecordId->getLong(), firstLastSpilled->getLong());
        EXPECT_GT(lastSpilledRecordId->getLong(), 0);
        EXPECT_LE(lastSpilledRecordId->getLong(), numDocs);
    }

    indexer.abortIndexBuild(operationContext(), coll, MultiIndexBlock::kNoopOnCleanUpFn);
}

// Sorter spills during the collection scan persist resume state with
// phase=kCollectionScan and the current scan position. On step-up, a new MultiIndexBlock
// initialized from that state must reopen the existing tables and resume the scan from the saved
// position rather than starting over.
TEST_F(MultiIndexBlockTest, ResumePdibDuringCollectionScan) {
    unittest::ServerParameterGuard ffContainerWrites{"featureFlagContainerWrites", true};
    unittest::ServerParameterGuard ffPDIB{"featureFlagPrimaryDrivenIndexBuilds", true};
    unittest::ServerParameterGuard ffResumable{"featureFlagResumablePrimaryDrivenIndexBuilds",
                                               true};

    auto prevMemLimitMB = maxIndexBuildMemoryUsageMegabytes.swap(1);
    ON_BLOCK_EXIT([prevMemLimitMB] { maxIndexBuildMemoryUsageMegabytes.store(prevMemLimitMB); });

    promoteMockReplCoordToPrimary(getServiceContext());

    const auto buildUUID = UUID::gen();
    auto configurePdib = [&](MultiIndexBlock& idx) {
        idx.setBuildUUID(buildUUID);
        idx.setIndexBuildMethod(IndexBuildMethodEnum::kPrimaryDriven);
        idx.setContainerWriteBehavior(ContainerWriteBehavior::kReplicate);
        idx.setIsResumable(true);
    };

    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);
    CollectionWriter coll(operationContext(), &acq);

    auto& engine = *operationContext()->getServiceContext()->getStorageEngine();
    auto indexBuildInfo =
        IndexBuildInfo(BSON("key" << BSON("a" << 1) << "name"
                                  << "a_1"
                                  << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                       "index-1",
                       engine);

    auto& indexer = *getIndexer();
    configurePdib(indexer);
    ASSERT_OK(indexer.init(operationContext(),
                           coll,
                           {indexBuildInfo},
                           MultiIndexBlock::kNoopOnInitFn,
                           MultiIndexBlock::InitMode::SteadyState,
                           boost::none));

    // 20 documents of 64 KB exceed the 1 MB sorter limit and force multiple mid-scan spills.
    {
        WriteUnitOfWork wuow(operationContext());
        std::string val(64 * 1024, 'a');
        for (auto i = 0; i < 20; ++i) {
            ASSERT_OK(
                Helpers::insert(operationContext(), coll.get(), BSON("_id" << i << "a" << val)));
        }
        wuow.commit();
    }

    ASSERT_OK(indexer.insertAllDocumentsInCollection(operationContext(), getNSS()));

    auto indexBuildIdent = ident::generateNewIndexBuildIdent(buildUUID);
    shard_role_details::getRecoveryUnit(operationContext())->abandonSnapshot();
    auto resumeInfo =
        index_builds::readAndParseResumeIndexInfo(&engine, operationContext(), indexBuildIdent);
    ASSERT_TRUE(resumeInfo);
    EXPECT_EQ(buildUUID, resumeInfo->getBuildUUID());
    // Override the phase to kCollectionScan to exercise the resume-from-mid-scan code path below.
    EXPECT_EQ(IndexBuildPhaseEnum::kBulkLoad, resumeInfo->getPhase());
    resumeInfo->setPhase(IndexBuildPhaseEnum::kCollectionScan);
    EXPECT_EQ(coll->uuid(), resumeInfo->getCollectionUUID());

    // The persisted scan position is a valid RecordId inside the 20-doc collection.
    // A valid spill checkpoint must satisfy 0 < position <= 20.
    // The resume point is the minimum `lastSpilledRecordId` across all indexes.
    auto minLastSpilled = index_builds::minLastSpilledRecordId(resumeInfo->getIndexes());
    ASSERT_TRUE(minLastSpilled);
    const auto savedPosition = *minLastSpilled;
    ASSERT_TRUE(savedPosition.isValid());
    EXPECT_GT(savedPosition.getLong(), 0);
    EXPECT_LE(savedPosition.getLong(), 20);

    // Per-index state: every ident allocated by the original IndexBuildInfo round-trips through
    // the persisted ResumeIndexInfo so that the resumed indexer reopens the same tables.
    ASSERT_EQ(1U, resumeInfo->getIndexes().size());
    const auto& indexState = resumeInfo->getIndexes()[0];
    EXPECT_EQ(*indexBuildInfo.sideWritesIdent, indexState.getSideWritesTable());
    ASSERT_TRUE(indexState.getSkippedRecordTrackerTable());
    EXPECT_EQ(*indexBuildInfo.skippedRecordsIdent, *indexState.getSkippedRecordTrackerTable());
    ASSERT_TRUE(indexState.getStorageIdentifier());
    EXPECT_EQ(*indexBuildInfo.sorterIdent, *indexState.getStorageIdentifier());
    EXPECT_EQ("a_1", indexState.getSpec()["name"].String());
    EXPECT_FALSE(indexState.getIsMultikey());

    // Simulate step-down: drop in-memory state without touching on-disk tables.
    indexer.markAsCleanedUp();

    // Simulate step-up resume: a new MultiIndexBlock for the same buildUUID initialized from the
    // persisted kCollectionScan resume info.
    MultiIndexBlock resumedIndexer;
    configurePdib(resumedIndexer);
    ASSERT_OK(resumedIndexer.init(operationContext(),
                                  coll,
                                  {indexBuildInfo},
                                  MultiIndexBlock::kNoopOnInitFn,
                                  MultiIndexBlock::InitMode::SteadyState,
                                  resumeInfo));

    // Continue the collection scan from the saved position. If savedPosition < 20 there are
    // remaining records to scan; if savedPosition == 20 the cursor is past the end and the call
    // is a no-op. Both must succeed.
    ASSERT_OK(
        resumedIndexer.insertAllDocumentsInCollection(operationContext(), getNSS(), savedPosition));

    resumedIndexer.abortIndexBuild(operationContext(), coll, MultiIndexBlock::kNoopOnCleanUpFn);
}

// A build that spilled during its scan and then resumed from the scan phase must still be treated
// as "spilled" even when the resumed scan portion is small enough that it does not spill again.
TEST_F(MultiIndexBlockTest, ResumeFromScanWithSpilledRangesPersistsLoadPhaseWithoutRespilling) {
    unittest::ServerParameterGuard ffContainerWrites{"featureFlagContainerWrites", true};
    unittest::ServerParameterGuard ffPDIB{"featureFlagPrimaryDrivenIndexBuilds", true};
    unittest::ServerParameterGuard ffResumable{"featureFlagResumablePrimaryDrivenIndexBuilds",
                                               true};

    auto prevMemLimitMB = maxIndexBuildMemoryUsageMegabytes.swap(1);
    ON_BLOCK_EXIT([prevMemLimitMB] { maxIndexBuildMemoryUsageMegabytes.store(prevMemLimitMB); });

    promoteMockReplCoordToPrimary(getServiceContext());

    const auto buildUUID = UUID::gen();
    auto configurePdib = [&](MultiIndexBlock& idx) {
        idx.setBuildUUID(buildUUID);
        idx.setIndexBuildMethod(IndexBuildMethodEnum::kPrimaryDriven);
        idx.setContainerWriteBehavior(ContainerWriteBehavior::kReplicate);
        idx.setIsResumable(true);
    };

    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);
    CollectionWriter coll{operationContext(), &acq};

    auto& engine = *operationContext()->getServiceContext()->getStorageEngine();
    auto indexBuildInfo =
        IndexBuildInfo(BSON("key" << BSON("a" << 1) << "name"
                                  << "a_1"
                                  << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                       "index-1",
                       engine);

    // Original build: 20 docs of 64 KB exceed the 1 MB limit and spill during the scan.
    auto& indexer = *getIndexer();
    configurePdib(indexer);
    ASSERT_OK(indexer.init(operationContext(),
                           coll,
                           {indexBuildInfo},
                           MultiIndexBlock::kNoopOnInitFn,
                           MultiIndexBlock::InitMode::SteadyState,
                           boost::none));
    {
        WriteUnitOfWork wuow{operationContext()};
        std::string val(64 * 1024, 'a');
        for (auto i = 0; i < 20; ++i) {
            ASSERT_OK(
                Helpers::insert(operationContext(), coll.get(), BSON("_id" << i << "a" << val)));
        }
        wuow.commit();
    }
    ASSERT_OK(indexer.insertAllDocumentsInCollection(operationContext(), getNSS()));

    auto indexBuildIdent = ident::generateNewIndexBuildIdent(buildUUID);
    shard_role_details::getRecoveryUnit(operationContext())->abandonSnapshot();
    auto resumeInfo =
        index_builds::readAndParseResumeIndexInfo(&engine, operationContext(), indexBuildIdent);
    ASSERT_TRUE(resumeInfo);
    // Precondition: the original build spilled, so its persisted state carries ranges.
    ASSERT_TRUE(resumeInfo->getIndexes()[0].getRanges());
    EXPECT_FALSE(resumeInfo->getIndexes()[0].getRanges()->empty());
    // Simulate a step-down mid-scan: override the persisted phase to kCollectionScan.
    resumeInfo->setPhase(IndexBuildPhaseEnum::kCollectionScan);
    auto savedPosition = index_builds::minLastSpilledRecordId(resumeInfo->getIndexes());
    EXPECT_TRUE(savedPosition);

    indexer.markAsCleanedUp();

    // Raise the memory budget so the resumed scan does not spill again, and install a fresh
    // observer so it captures only the resumed build's container writes.
    maxIndexBuildMemoryUsageMegabytes.store(1024);
    auto& observer = installResumeStateContainerObserver(operationContext());

    MultiIndexBlock resumedIndexer;
    configurePdib(resumedIndexer);
    ASSERT_OK(resumedIndexer.init(operationContext(),
                                  coll,
                                  {indexBuildInfo},
                                  MultiIndexBlock::kNoopOnInitFn,
                                  MultiIndexBlock::InitMode::SteadyState,
                                  resumeInfo));
    ASSERT_OK(resumedIndexer.insertAllDocumentsInCollection(
        operationContext(), getNSS(), *savedPosition));

    // The resumed build saw the prior ranges and treated it as spilled so, even though the resumed
    // scan did not spill, the load transition force-spilled the remainder and updated the persisted
    // phase to the load phase.
    auto isMetadataKey = [](const auto& op) {
        return std::holds_alternative<int64_t>(op.key) && std::get<int64_t>(op.key) == 1;
    };
    bool wroteBulkLoadMetadata = false;
    auto scanForBulkLoad = [&](const std::vector<ResumeStateContainerInsertObserver::Op>& ops) {
        for (const auto& op : ops) {
            if (op.ident != indexBuildIdent || !isMetadataKey(op)) {
                continue;
            }
            auto metadata = IndexBuildMetadata::parse(BSONObj(op.value.data()),
                                                      IDLParserContext("IndexBuildMetadata"));
            if (metadata.getPhase() == IndexBuildPhaseEnum::kBulkLoad) {
                wroteBulkLoadMetadata = true;
            }
        }
    };
    scanForBulkLoad(observer.inserts);
    scanForBulkLoad(observer.updates);
    EXPECT_TRUE(wroteBulkLoadMetadata);

    resumedIndexer.abortIndexBuild(operationContext(), coll, MultiIndexBlock::kNoopOnCleanUpFn);
}

TEST_F(MultiIndexBlockTest, PdibResumedScanSkipsRecordsAtOrBeforePerIndexLastSpilledRecordId) {
    unittest::ServerParameterGuard ffContainerWrites{"featureFlagContainerWrites", true};
    unittest::ServerParameterGuard ffPDIB{"featureFlagPrimaryDrivenIndexBuilds", true};
    unittest::ServerParameterGuard ffResumable{"featureFlagResumablePrimaryDrivenIndexBuilds",
                                               true};

    auto prevMemLimitMB = maxIndexBuildMemoryUsageMegabytes.swap(1);
    ON_BLOCK_EXIT([prevMemLimitMB] { maxIndexBuildMemoryUsageMegabytes.store(prevMemLimitMB); });

    promoteMockReplCoordToPrimary(getServiceContext());

    auto buildUUID = UUID::gen();
    auto configurePdib = [&](MultiIndexBlock& idx) {
        idx.setBuildUUID(buildUUID);
        idx.setIndexBuildMethod(IndexBuildMethodEnum::kPrimaryDriven);
        idx.setContainerWriteBehavior(ContainerWriteBehavior::kReplicate);
        idx.setIsResumable(true);
    };

    auto& engine = *operationContext()->getServiceContext()->getStorageEngine();
    auto makeInfo = [&](std::string_view field, std::string_view ident) {
        return IndexBuildInfo{BSON("key" << BSON(field << 1) << "name"
                                         << (std::string(field) + "_1") << "v"
                                         << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                              std::string(ident),
                              engine};
    };
    std::vector<IndexBuildInfo> infos{
        makeInfo("a", "index-1"), makeInfo("b", "index-2"), makeInfo("c", "index-3")};

    // The setup runs phase 1 with `initialDocs` docs, capturing a real ResumeIndexInfo whose
    // originalLastSpilled falls in (0, initialDocs]. Then `extraDocs` more docs are inserted before
    // resume, so the resumed scan has records originalLastSpilled+1..totalDocs available to
    // differentiate per-index skip behavior. Choosing offsets 0, 3, 6 ensures
    // originalLastSpilled + 6 < totalDocs for any originalLastSpilled in (0, initialDocs] = (0,
    // 20].
    constexpr auto initialDocs = 20;
    constexpr auto extraDocs = 10;
    constexpr auto totalDocs = initialDocs + extraDocs;

    boost::optional<ResumeIndexInfo> resumeInfo;
    {
        auto acq =
            acquireCollection(operationContext(),
                              CollectionAcquisitionRequest::fromOpCtx(
                                  operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                              MODE_X);
        CollectionWriter coll{operationContext(), &acq};

        {
            WriteUnitOfWork wuow{operationContext()};
            std::string val(64 * 1024, 'a');
            for (auto i = 0; i < initialDocs; ++i) {
                ASSERT_OK(
                    Helpers::insert(operationContext(),
                                    coll.get(),
                                    BSON("_id" << i << "a" << val << "b" << val << "c" << val)));
            }
            wuow.commit();
        }

        auto& indexer = *getIndexer();
        configurePdib(indexer);
        ASSERT_OK(indexer.init(operationContext(),
                               coll,
                               infos,
                               MultiIndexBlock::kNoopOnInitFn,
                               MultiIndexBlock::InitMode::SteadyState,
                               boost::none));

        // Run phase 1 to completion. The three indexes share a small per-index memory budget, so
        // the sorters spill repeatedly during the scan; the last spill captures
        // lastSpilledRecordId = originalLastSpilled for some value in (0, initialDocs].
        ASSERT_OK(indexer.insertAllDocumentsInCollection(operationContext(), getNSS()));

        auto indexBuildIdent = ident::generateNewIndexBuildIdent(buildUUID);
        shard_role_details::getRecoveryUnit(operationContext())->abandonSnapshot();
        resumeInfo =
            index_builds::readAndParseResumeIndexInfo(&engine, operationContext(), indexBuildIdent);
        ASSERT_TRUE(resumeInfo);
        ASSERT_EQ(resumeInfo->getIndexes().size(), infos.size());

        // To exercise the resume-from-mid-scan code path below, synthesize a kCollectionScan resume
        // info from what was just persisted.
        ASSERT_EQ(IndexBuildPhaseEnum::kBulkLoad, resumeInfo->getPhase());
        resumeInfo->setPhase(IndexBuildPhaseEnum::kCollectionScan);

        indexer.markAsCleanedUp();
    }

    // Insert `extraDocs` more documents so the resumed scan sees records beyond
    // originalLastSpilled. These docs exist on disk but aren't represented in any sorter's spilled
    // state.
    {
        auto acq =
            acquireCollection(operationContext(),
                              CollectionAcquisitionRequest::fromOpCtx(
                                  operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                              MODE_X);
        WriteUnitOfWork wuow{operationContext()};
        std::string val(64 * 1024, 'a');
        for (auto i = initialDocs; i < totalDocs; ++i) {
            ASSERT_OK(Helpers::insert(operationContext(),
                                      acq.getCollectionPtr(),
                                      BSON("_id" << i << "a" << val << "b" << val << "c" << val)));
        }
        wuow.commit();
    }

    auto persistedIndexes = resumeInfo->getIndexes();
    ASSERT_TRUE(persistedIndexes[0].getLastSpilledRecordId());
    auto originalLastSpilled = persistedIndexes[0].getLastSpilledRecordId()->getLong();

    // The expected per-index numEntries below is originalLastSpilled pre-existing spilled keys plus
    // `totalDocs - mutated` keys added by the resumed scan, which simplifies to
    // `totalDocs - offset` independent of originalLastSpilled. Offsets 0, 3, 6 keep the test stable
    // for any originalLastSpilled in (0, initialDocs].
    ASSERT_GTE(originalLastSpilled, 1);
    ASSERT_LE(originalLastSpilled, initialDocs);

    persistedIndexes[0].setLastSpilledRecordId(RecordId{originalLastSpilled});
    persistedIndexes[1].setLastSpilledRecordId(RecordId{originalLastSpilled + 3});
    persistedIndexes[2].setLastSpilledRecordId(RecordId{originalLastSpilled + 6});
    resumeInfo->setIndexes(std::move(persistedIndexes));

    MultiIndexBlock resumedIndexer;
    configurePdib(resumedIndexer);
    {
        auto coll = acquireCollection(
            operationContext(),
            CollectionAcquisitionRequest(getNSS(),
                                         PlacementConcern::kPretendUnsharded,
                                         repl::ReadConcernArgs::get(operationContext()),
                                         AcquisitionPrerequisites::kWrite),
            MODE_X);
        CollectionWriter collWriter{operationContext(), &coll};
        ASSERT_OK(resumedIndexer.init(operationContext(),
                                      collWriter,
                                      infos,
                                      MultiIndexBlock::kNoopOnInitFn,
                                      MultiIndexBlock::InitMode::SteadyState,
                                      resumeInfo));
    }

    // Resume the collection scan from the beginning.
    ASSERT_OK(resumedIndexer.insertAllDocumentsInCollection(operationContext(), getNSS()));

    // Per-index numEntries = originalLastSpilled (pre-existing spilled keys) + (totalDocs -
    // mutated) keys added by the resumed scan. With mutated_i = originalLastSpilled + offset_i,
    // this collapses to totalDocs - offset_i, independent of originalLastSpilled.
    {
        auto coll = acquireCollection(
            operationContext(),
            CollectionAcquisitionRequest(getNSS(),
                                         PlacementConcern::kPretendUnsharded,
                                         repl::ReadConcernArgs::get(operationContext()),
                                         AcquisitionPrerequisites::kRead),
            MODE_IS);
        auto numEntries = [&](std::string_view name) {
            auto* entry = coll.getCollectionPtr()->getIndexCatalog()->findIndexByName(
                operationContext(), name, IndexCatalog::InclusionPolicy::kUnfinished);
            ASSERT(entry);
            return entry->accessMethod()->asSortedData()->getSortedDataInterface()->numEntries(
                operationContext(), *shard_role_details::getRecoveryUnit(operationContext()));
        };
        EXPECT_EQ(numEntries("a_1"), totalDocs);
        EXPECT_EQ(numEntries("b_1"), totalDocs - 3);
        EXPECT_EQ(numEntries("c_1"), totalDocs - 6);
    }

    {
        auto collForAbort = acquireCollection(
            operationContext(),
            CollectionAcquisitionRequest(getNSS(),
                                         PlacementConcern::kPretendUnsharded,
                                         repl::ReadConcernArgs::get(operationContext()),
                                         AcquisitionPrerequisites::kWrite),
            MODE_X);
        CollectionWriter collWriter{operationContext(), &collForAbort};
        resumedIndexer.abortIndexBuild(
            operationContext(), collWriter, MultiIndexBlock::kNoopOnCleanUpFn);
    }
}

TEST_F(MultiIndexBlockTest, ResumeRestoresLastSpilledRecordId) {
    unittest::ServerParameterGuard ffContainerWrites{"featureFlagContainerWrites", true};
    unittest::ServerParameterGuard ffPDIB{"featureFlagPrimaryDrivenIndexBuilds", true};
    unittest::ServerParameterGuard ffResumable{"featureFlagResumablePrimaryDrivenIndexBuilds",
                                               true};

    auto prevMemLimitMB = maxIndexBuildMemoryUsageMegabytes.swap(1);
    ON_BLOCK_EXIT([prevMemLimitMB] { maxIndexBuildMemoryUsageMegabytes.store(prevMemLimitMB); });

    promoteMockReplCoordToPrimary(getServiceContext());

    auto buildUUID = UUID::gen();
    auto configurePdib = [&](MultiIndexBlock& idx) {
        idx.setBuildUUID(buildUUID);
        idx.setIndexBuildMethod(IndexBuildMethodEnum::kPrimaryDriven);
        idx.setContainerWriteBehavior(ContainerWriteBehavior::kReplicate);
        idx.setIsResumable(true);
    };

    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);
    CollectionWriter coll{operationContext(), &acq};

    auto& engine = *operationContext()->getServiceContext()->getStorageEngine();
    auto indexBuildInfo =
        IndexBuildInfo(BSON("key" << BSON("a" << 1) << "name"
                                  << "a_1"
                                  << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                       "index-1",
                       engine);

    auto& indexer = *getIndexer();
    configurePdib(indexer);
    ASSERT_OK(indexer.init(operationContext(),
                           coll,
                           {indexBuildInfo},
                           MultiIndexBlock::kNoopOnInitFn,
                           MultiIndexBlock::InitMode::SteadyState,
                           boost::none));

    {
        WriteUnitOfWork wuow{operationContext()};
        std::string val(64 * 1024, 'a');
        for (auto i = 0; i < 20; ++i) {
            ASSERT_OK(
                Helpers::insert(operationContext(), coll.get(), BSON("_id" << i << "a" << val)));
        }
        wuow.commit();
    }

    ASSERT_OK(indexer.insertAllDocumentsInCollection(operationContext(), getNSS()));

    auto indexBuildIdent = ident::generateNewIndexBuildIdent(buildUUID);
    shard_role_details::getRecoveryUnit(operationContext())->abandonSnapshot();
    auto originalResumeInfo =
        index_builds::readAndParseResumeIndexInfo(&engine, operationContext(), indexBuildIdent);
    ASSERT_TRUE(originalResumeInfo);
    // Override the phase to kCollectionScan to exercise the resume-from-mid-scan code path below.
    EXPECT_EQ(IndexBuildPhaseEnum::kBulkLoad, originalResumeInfo->getPhase());
    originalResumeInfo->setPhase(IndexBuildPhaseEnum::kCollectionScan);
    ASSERT_EQ(originalResumeInfo->getIndexes().size(), 1);
    auto originalLastSpilledRecordId = originalResumeInfo->getIndexes()[0].getLastSpilledRecordId();
    ASSERT_TRUE(originalLastSpilledRecordId);

    // Simulate step-down.
    indexer.markAsCleanedUp();

    // Simulate step-up.
    MultiIndexBlock resumedIndexer;
    configurePdib(resumedIndexer);
    ASSERT_OK(resumedIndexer.init(operationContext(),
                                  coll,
                                  {indexBuildInfo},
                                  MultiIndexBlock::kNoopOnInitFn,
                                  MultiIndexBlock::InitMode::SteadyState,
                                  originalResumeInfo));
    resumedIndexer.persistResumeState(operationContext(), coll.get());

    shard_role_details::getRecoveryUnit(operationContext())->abandonSnapshot();
    auto resumedResumeInfo =
        index_builds::readAndParseResumeIndexInfo(&engine, operationContext(), indexBuildIdent);
    ASSERT_TRUE(resumedResumeInfo);
    ASSERT_EQ(resumedResumeInfo->getIndexes().size(), 1);
    auto resumedLastSpilled = resumedResumeInfo->getIndexes()[0].getLastSpilledRecordId();
    ASSERT_TRUE(resumedLastSpilled);
    EXPECT_EQ(resumedLastSpilled->getLong(), originalLastSpilledRecordId->getLong());

    resumedIndexer.abortIndexBuild(operationContext(), coll, MultiIndexBlock::kNoopOnCleanUpFn);
}

TEST_F(MultiIndexBlockTest, ResumePdibDuringLoad) {
    unittest::ServerParameterGuard ffContainerWrites{"featureFlagContainerWrites", true};
    unittest::ServerParameterGuard ffPDIB{"featureFlagPrimaryDrivenIndexBuilds", true};
    unittest::ServerParameterGuard ffResumable{"featureFlagResumablePrimaryDrivenIndexBuilds",
                                               true};
    unittest::ServerParameterGuard resumeStateInterval{
        "primaryDrivenIndexBuildLoadResumeStateWriteIntervalKeys", 5};

    auto prevMemLimitMB = maxIndexBuildMemoryUsageMegabytes.swap(1);
    ON_BLOCK_EXIT([prevMemLimitMB] { maxIndexBuildMemoryUsageMegabytes.store(prevMemLimitMB); });

    promoteMockReplCoordToPrimary(getServiceContext());

    auto buildUUID = UUID::gen();
    auto configurePdib = [&](MultiIndexBlock& idx) {
        idx.setBuildUUID(buildUUID);
        idx.setIndexBuildMethod(IndexBuildMethodEnum::kPrimaryDriven);
        idx.setContainerWriteBehavior(ContainerWriteBehavior::kReplicate);
        idx.setIsResumable(true);
    };

    auto& engine = *operationContext()->getServiceContext()->getStorageEngine();
    auto indexBuildInfo =
        IndexBuildInfo(BSON("key" << BSON("a" << 1) << "name"
                                  << "a_1"
                                  << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                       "index-1",
                       engine);

    boost::optional<ResumeIndexInfo> resumeInfo;
    UUID collectionUUID = UUID::gen();
    auto numDocs = 20;
    {
        auto acq =
            acquireCollection(operationContext(),
                              CollectionAcquisitionRequest::fromOpCtx(
                                  operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                              MODE_X);
        CollectionWriter coll(operationContext(), &acq);
        collectionUUID = acq.uuid();

        auto& indexer = *getIndexer();
        configurePdib(indexer);
        ASSERT_OK(indexer.init(operationContext(),
                               coll,
                               {indexBuildInfo},
                               MultiIndexBlock::kNoopOnInitFn,
                               MultiIndexBlock::InitMode::SteadyState,
                               boost::none));

        {
            WriteUnitOfWork wuow(operationContext());
            std::string val(64 * 1024, 'a');
            for (auto i = 0; i < numDocs; ++i) {
                ASSERT_OK(Helpers::insert(
                    operationContext(), coll.get(), BSON("_id" << i << "a" << val)));
            }
            wuow.commit();
        }

        ASSERT_OK(indexer.insertAllDocumentsInCollection(operationContext(), getNSS()));

        auto indexBuildIdent = ident::generateNewIndexBuildIdent(buildUUID);
        shard_role_details::getRecoveryUnit(operationContext())->abandonSnapshot();
        resumeInfo =
            index_builds::readAndParseResumeIndexInfo(&engine, operationContext(), indexBuildIdent);
        ASSERT_TRUE(resumeInfo);
        EXPECT_EQ(buildUUID, resumeInfo->getBuildUUID());
        EXPECT_EQ(IndexBuildPhaseEnum::kBulkLoad, resumeInfo->getPhase());
        EXPECT_EQ(collectionUUID, resumeInfo->getCollectionUUID());

        EXPECT_FALSE(resumeInfo->getCollectionScanPosition());
        ASSERT_EQ(resumeInfo->getIndexes().size(), 1);
        const auto& indexState = resumeInfo->getIndexes()[0];
        EXPECT_EQ(*indexBuildInfo.sideWritesIdent, indexState.getSideWritesTable());
        ASSERT_TRUE(indexState.getSkippedRecordTrackerTable());
        EXPECT_EQ(*indexState.getSkippedRecordTrackerTable(), *indexBuildInfo.skippedRecordsIdent);
        ASSERT_TRUE(indexState.getStorageIdentifier());
        EXPECT_EQ(*indexState.getStorageIdentifier(), *indexBuildInfo.sorterIdent);
        EXPECT_EQ(indexState.getSpec()["name"].String(), "a_1");
        EXPECT_FALSE(indexState.getIsMultikey());
        ASSERT_TRUE(indexState.getRanges());
        EXPECT_FALSE(indexState.getRanges()->empty());

        indexer.markAsCleanedUp();
    }

    MultiIndexBlock resumedIndexer;
    configurePdib(resumedIndexer);
    {
        auto coll = acquireCollection(
            operationContext(),
            CollectionAcquisitionRequest(getNSS(),
                                         PlacementConcern::kPretendUnsharded,
                                         repl::ReadConcernArgs::get(operationContext()),
                                         AcquisitionPrerequisites::kWrite),
            MODE_X);
        CollectionWriter collWriter(operationContext(), &coll);
        ASSERT_OK(resumedIndexer.init(operationContext(),
                                      collWriter,
                                      {indexBuildInfo},
                                      MultiIndexBlock::kNoopOnInitFn,
                                      MultiIndexBlock::InitMode::SteadyState,
                                      resumeInfo));
    }

    {
        auto coll = acquireCollection(
            operationContext(),
            CollectionAcquisitionRequest(getNSS(),
                                         PlacementConcern::kPretendUnsharded,
                                         repl::ReadConcernArgs::get(operationContext()),
                                         AcquisitionPrerequisites::kWrite),
            MODE_IX);
        ASSERT_OK(resumedIndexer.dumpInsertsFromBulk(operationContext(), coll));

        auto* entry = coll.getCollectionPtr()->getIndexCatalog()->findIndexByName(
            operationContext(), "a_1", IndexCatalog::InclusionPolicy::kUnfinished);
        ASSERT(entry);
        EXPECT_EQ(entry->accessMethod()->asSortedData()->getSortedDataInterface()->numEntries(
                      operationContext(), *shard_role_details::getRecoveryUnit(operationContext())),
                  numDocs);
    }

    {
        auto coll = acquireCollection(
            operationContext(),
            CollectionAcquisitionRequest(getNSS(),
                                         PlacementConcern::kPretendUnsharded,
                                         repl::ReadConcernArgs::get(operationContext()),
                                         AcquisitionPrerequisites::kWrite),
            MODE_X);
        CollectionWriter collWriter(operationContext(), &coll);
        resumedIndexer.abortIndexBuild(
            operationContext(), collWriter, MultiIndexBlock::kNoopOnCleanUpFn);
    }
}

TEST_F(MultiIndexBlockTest, ResumedPdibSpillerContinuesContainerKeysPastPriorRanges) {
    unittest::ServerParameterGuard ffContainerWrites{"featureFlagContainerWrites", true};
    unittest::ServerParameterGuard ffPDIB{"featureFlagPrimaryDrivenIndexBuilds", true};
    unittest::ServerParameterGuard ffResumable{"featureFlagResumablePrimaryDrivenIndexBuilds",
                                               true};
    unittest::ServerParameterGuard memUsage{"maxIndexBuildMemoryUsageMegabytes", 1};

    promoteMockReplCoordToPrimary(getServiceContext());

    auto buildUUID = UUID::gen();
    auto configurePdib = [&](MultiIndexBlock& idx) {
        idx.setBuildUUID(buildUUID);
        idx.setIndexBuildMethod(IndexBuildMethodEnum::kPrimaryDriven);
        idx.setContainerWriteBehavior(ContainerWriteBehavior::kReplicate);
        idx.setIsResumable(true);
    };

    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);
    CollectionWriter coll{operationContext(), &acq};
    auto& engine = *operationContext()->getServiceContext()->getStorageEngine();

    IndexBuildInfo indexBuildInfo{BSON("key" << BSON("a" << 1) << "name"
                                             << "a_1"
                                             << "v"
                                             << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                                  "index-1",
                                  engine};

    auto insertBigDocs = [&](int firstId, int count) {
        WriteUnitOfWork wuow{operationContext()};
        std::string val(64 * 1024, 'a');
        for (int i = 0; i < count; ++i) {
            ASSERT_OK(Helpers::insert(
                operationContext(), coll.get(), BSON("_id" << (firstId + i) << "a" << val)));
        }
        wuow.commit();
    };

    auto& indexer = *getIndexer();
    configurePdib(indexer);
    ASSERT_OK(indexer.init(operationContext(),
                           coll,
                           {indexBuildInfo},
                           MultiIndexBlock::kNoopOnInitFn,
                           MultiIndexBlock::InitMode::SteadyState,
                           boost::none));

    // Insert enough data for the indexer to spill.
    insertBigDocs(0, 60);
    ASSERT_OK(indexer.insertAllDocumentsInCollection(operationContext(), getNSS()));

    auto indexBuildIdent = ident::generateNewIndexBuildIdent(buildUUID);
    shard_role_details::getRecoveryUnit(operationContext())->abandonSnapshot();
    auto resumeInfo =
        index_builds::readAndParseResumeIndexInfo(&engine, operationContext(), indexBuildIdent);
    ASSERT(resumeInfo);
    ASSERT_EQ(resumeInfo->getIndexes().size(), 1);
    auto& priorRanges = resumeInfo->getIndexes()[0].getRanges();
    ASSERT(priorRanges);
    ASSERT_FALSE(priorRanges->empty());
    auto prevLastEnd = priorRanges->back().getEnd();
    EXPECT_GT(prevLastEnd, 1);

    indexer.markAsCleanedUp();
    resumeInfo->setPhase(IndexBuildPhaseEnum::kCollectionScan);

    // Insert more documents so that the resumed indexer does more spilling.
    insertBigDocs(60, 60);

    MultiIndexBlock resumedIndexer;
    configurePdib(resumedIndexer);
    ASSERT_OK(resumedIndexer.init(operationContext(),
                                  coll,
                                  {indexBuildInfo},
                                  MultiIndexBlock::kNoopOnInitFn,
                                  MultiIndexBlock::InitMode::SteadyState,
                                  resumeInfo));

    // Re-scan the whole collection so the resumed indexer spills again.
    ASSERT_OK(
        resumedIndexer.insertAllDocumentsInCollection(operationContext(), getNSS(), boost::none));

    shard_role_details::getRecoveryUnit(operationContext())->abandonSnapshot();
    auto resumeInfo2 =
        index_builds::readAndParseResumeIndexInfo(&engine, operationContext(), indexBuildIdent);
    ASSERT(resumeInfo2);
    ASSERT_EQ(resumeInfo2->getIndexes().size(), 1);
    const auto& allRanges = resumeInfo2->getIndexes()[0].getRanges();
    ASSERT_TRUE(allRanges && !allRanges->empty());

    for (size_t i = 0; i < allRanges->size(); ++i) {
        EXPECT_GE((*allRanges)[i].getStart(), prevLastEnd)
            << "range " << i << " starts at " << (*allRanges)[i].getStart()
            << ", below prevLastEnd=" << prevLastEnd
            << " — resumed spiller did not advance past prior ranges";
    }
    for (size_t i = 1; i < allRanges->size(); ++i) {
        EXPECT_GE((*allRanges)[i].getStart(), (*allRanges)[i - 1].getEnd());
    }

    resumedIndexer.abortIndexBuild(operationContext(), coll, MultiIndexBlock::kNoopOnCleanUpFn);
}

TEST_F(MultiIndexBlockTest, DoNotWriteStateToContainerOnSpillWhenNotResumable) {
    unittest::ServerParameterGuard ffContainerWrites{"featureFlagContainerWrites", true};
    unittest::ServerParameterGuard ffPDIB{"featureFlagPrimaryDrivenIndexBuilds", true};
    unittest::ServerParameterGuard ffResumable{"featureFlagResumablePrimaryDrivenIndexBuilds",
                                               true};

    // Lower the per-build memory limit to 1 MB.
    auto prevMemLimitMB = maxIndexBuildMemoryUsageMegabytes.swap(1);
    ON_BLOCK_EXIT([prevMemLimitMB] { maxIndexBuildMemoryUsageMegabytes.store(prevMemLimitMB); });

    promoteMockReplCoordToPrimary(getServiceContext());
    auto& observer = installResumeStateContainerObserver(operationContext());

    auto& indexer = *getIndexer();
    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);
    CollectionWriter coll(operationContext(), &acq);

    auto buildUUID = UUID::gen();
    indexer.setBuildUUID(buildUUID);
    indexer.setIndexBuildMethod(IndexBuildMethodEnum::kPrimaryDriven);
    indexer.setContainerWriteBehavior(ContainerWriteBehavior::kReplicate);
    indexer.setIsResumable(false);

    // Insert enough indexable data to exceed the 1 MB memory limit. 20 documents with 64 KB strings
    // puts us comfortably above the limit.
    WriteUnitOfWork wuow(operationContext());
    std::string val(64 * 1024, 'a');
    for (auto i = 0; i < 20; ++i) {
        ASSERT_OK(Helpers::insert(operationContext(), coll.get(), BSON("_id" << i << "a" << val)));
    }
    wuow.commit();

    auto& engine = *operationContext()->getServiceContext()->getStorageEngine();
    auto indexBuildInfo =
        IndexBuildInfo(BSON("key" << BSON("a" << 1) << "name"
                                  << "a_1"
                                  << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                       "index-1",
                       engine);

    ASSERT_OK(indexer.init(operationContext(),
                           coll,
                           {indexBuildInfo},
                           MultiIndexBlock::kNoopOnInitFn,
                           MultiIndexBlock::InitMode::SteadyState,
                           boost::none));

    auto indexBuildIdent = ident::generateNewIndexBuildIdent(buildUUID);
    EXPECT_FALSE(engine.getEngine()->hasIdent(
        *shard_role_details::getRecoveryUnit(operationContext()), indexBuildIdent));

    // Insert the data into the sorter. The first spill will trigger an insert into the index build
    // ident, and subsequent spills will trigger updates to the index build ident.
    ASSERT_OK(indexer.insertAllDocumentsInCollection(operationContext(), getNSS()));
    EXPECT_EQ(observer.countInsertsForIdent(indexBuildIdent), 0);
    EXPECT_GE(observer.countUpdatesForIdent(indexBuildIdent), 0);

    indexer.abortIndexBuild(operationContext(), coll, MultiIndexBlock::kNoopOnCleanUpFn);
}

TEST_F(MultiIndexBlockTest, SeedWriteSurvivesWriteConflict) {
    unittest::ServerParameterGuard ffContainerWrites{"featureFlagContainerWrites", true};
    unittest::ServerParameterGuard ffPDIB{"featureFlagPrimaryDrivenIndexBuilds", true};
    unittest::ServerParameterGuard ffResumable{"featureFlagResumablePrimaryDrivenIndexBuilds",
                                               true};

    promoteMockReplCoordToPrimary(getServiceContext());

    auto indexer = getIndexer();
    const auto buildUUID = UUID::gen();
    indexer->setBuildUUID(buildUUID);
    indexer->setIndexBuildMethod(IndexBuildMethodEnum::kPrimaryDriven);
    indexer->setContainerWriteBehavior(ContainerWriteBehavior::kReplicate);
    indexer->setIsResumable(true);

    AutoGetCollection autoColl(operationContext(), getNSS(), MODE_X);
    CollectionWriter coll(operationContext(), autoColl);
    {
        WriteUnitOfWork wuow(operationContext());
        ASSERT_OK(Helpers::insert(operationContext(), *autoColl, BSON("_id" << 0 << "a" << 1)));
        wuow.commit();
    }

    auto* storageEngine = operationContext()->getServiceContext()->getStorageEngine();
    auto indexBuildInfo =
        IndexBuildInfo(BSON("key" << BSON("a" << 1) << "name"
                                  << "a_1"
                                  << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                       "index-1",
                       *storageEngine);

    ASSERT_OK(indexer->init(operationContext(),
                            coll,
                            {indexBuildInfo},
                            MultiIndexBlock::kNoopOnInitFn,
                            MultiIndexBlock::InitMode::SteadyState,
                            boost::none));

    // Inject a single WCE — the seed write's `writeConflictRetry` must absorb it and retry.
    auto failPoint = enableWriteConflictForWrites(
        FailPoint::ModeOptions{.mode = FailPoint::Mode::nTimes, .val = 1});
    ASSERT_OK(indexer->insertAllDocumentsInCollection(operationContext(), getNSS()));
    EXPECT_EQ(1, failPoint->wait());

    // After the retry, the table contains exactly 1 + numIndexes records.
    auto indexBuildIdent = ident::generateNewIndexBuildIdent(buildUUID);
    shard_role_details::getRecoveryUnit(operationContext())->abandonSnapshot();
    auto& ru = *shard_role_details::getRecoveryUnit(operationContext());
    auto rs =
        storageEngine->getEngine()->getInternalRecordStore(ru, indexBuildIdent, KeyFormat::Long);
    auto cursor = rs->getCursor(operationContext(), ru);
    size_t count = 0;
    while (cursor->next()) {
        ++count;
    }
    EXPECT_EQ(count, 2);

    indexer->abortIndexBuild(operationContext(), coll, MultiIndexBlock::kNoopOnCleanUpFn);
}

TEST_F(MultiIndexBlockTest, SpillsDoNotWriteIndexBuildMetadata) {
    unittest::ServerParameterGuard ffContainerWrites{"featureFlagContainerWrites", true};
    unittest::ServerParameterGuard ffPDIB{"featureFlagPrimaryDrivenIndexBuilds", true};
    unittest::ServerParameterGuard ffResumable{"featureFlagResumablePrimaryDrivenIndexBuilds",
                                               true};
    unittest::ServerParameterGuard memUsage{"maxIndexBuildMemoryUsageMegabytes", 2};
    unittest::ServerParameterGuard iteratorsMemoryPct{"maxIteratorsMemoryUsagePercentage", 1};

    promoteMockReplCoordToPrimary(getServiceContext());
    auto& observer = installResumeStateContainerObserver(operationContext());

    auto& indexer = *getIndexer();
    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);
    CollectionWriter coll{operationContext(), &acq};

    auto buildUUID = UUID::gen();
    indexer.setBuildUUID(buildUUID);
    indexer.setIndexBuildMethod(IndexBuildMethodEnum::kPrimaryDriven);
    indexer.setContainerWriteBehavior(ContainerWriteBehavior::kReplicate);
    indexer.setIsResumable(true);

    {
        WriteUnitOfWork wuow{operationContext()};
        std::string val(64 * 1024, 'a');
        for (auto i = 0; i < 300; ++i) {
            ASSERT_OK(
                Helpers::insert(operationContext(), coll.get(), BSON("_id" << i << "a" << val)));
        }
        wuow.commit();
    }

    auto indexBuildInfo =
        IndexBuildInfo(BSON("key" << BSON("a" << 1) << "name"
                                  << "a_1"
                                  << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                       "index-1",
                       *operationContext()->getServiceContext()->getStorageEngine());

    ASSERT_OK(indexer.init(operationContext(),
                           coll,
                           {indexBuildInfo},
                           MultiIndexBlock::kNoopOnInitFn,
                           MultiIndexBlock::InitMode::SteadyState,
                           boost::none));

    auto indexBuildIdent = ident::generateNewIndexBuildIdent(buildUUID);
    ASSERT_OK(indexer.insertAllDocumentsInCollection(operationContext(), getNSS()));

    std::vector<IndexBuildMetadata> metadataWrites;
    auto collectMetadata = [&](const std::vector<ResumeStateContainerInsertObserver::Op>& ops) {
        for (const auto& op : ops) {
            if (op.ident != indexBuildIdent) {
                continue;
            }
            const auto* keyPtr = std::get_if<int64_t>(&op.key);
            if (!keyPtr || *keyPtr != 1) {
                continue;
            }
            metadataWrites.push_back(IndexBuildMetadata::parse(
                BSONObj(op.value.data()), IDLParserContext("IndexBuildMetadata")));
        }
    };
    collectMetadata(observer.inserts);
    collectMetadata(observer.updates);

    // The only key=1 writes are the transitions to the scan and load phases.
    ASSERT_EQ(metadataWrites.size(), 2);
    EXPECT_EQ(buildUUID, metadataWrites[0].getBuildUUID());
    EXPECT_EQ(buildUUID, metadataWrites[1].getBuildUUID());
    EXPECT_EQ(IndexBuildPhaseEnum::kCollectionScan, metadataWrites[0].getPhase());
    EXPECT_EQ(IndexBuildPhaseEnum::kBulkLoad, metadataWrites[1].getPhase());

    indexer.abortIndexBuild(operationContext(), coll, MultiIndexBlock::kNoopOnCleanUpFn);
}


TEST_F(MultiIndexBlockTest, LoadWritesResumeStatePeriodicallyForPrimaryDrivenBuild) {
    unittest::ServerParameterGuard ffContainerWrites{"featureFlagContainerWrites", true};
    unittest::ServerParameterGuard ffPDIB{"featureFlagPrimaryDrivenIndexBuilds", true};
    unittest::ServerParameterGuard ffResumable{"featureFlagResumablePrimaryDrivenIndexBuilds",
                                               true};
    // Force frequent batch commits and resume-state writes during the load phase.
    unittest::ServerParameterGuard insertionBatchSize{
        "primaryDrivenIndexBuildIndexInsertionBatchSize", 5};
    unittest::ServerParameterGuard resumeStateInterval{
        "primaryDrivenIndexBuildLoadResumeStateWriteIntervalKeys", 10};
    // Periodic load-phase resume-state writes only happen when the build spilled during the scan.
    // Force spilling with a tiny memory budget and large index keys.
    unittest::ServerParameterGuard memUsage{"maxIndexBuildMemoryUsageMegabytes", 2};
    unittest::ServerParameterGuard iteratorsMemoryPct{"maxIteratorsMemoryUsagePercentage", 1};

    promoteMockReplCoordToPrimary(getServiceContext());
    auto& observer = installResumeStateContainerObserver(operationContext());

    auto& indexer = *getIndexer();
    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);
    CollectionWriter coll(operationContext(), &acq);

    auto buildUUID = UUID::gen();
    indexer.setBuildUUID(buildUUID);
    indexer.setIndexBuildMethod(IndexBuildMethodEnum::kPrimaryDriven);
    indexer.setContainerWriteBehavior(ContainerWriteBehavior::kReplicate);
    indexer.setIsResumable(true);

    // 50 distinct ~64KB keys (~3.2MB total) exceed the 2MB budget above, forcing at least one spill
    // during the scan phase.
    WriteUnitOfWork wuow(operationContext());
    for (auto i = 0; i < 50; ++i) {
        ASSERT_OK(Helpers::insert(
            operationContext(),
            coll.get(),
            BSON("_id" << i << "a" << (std::to_string(i) + std::string(64 * 1024, 'a')))));
    }
    wuow.commit();

    auto& engine = *operationContext()->getServiceContext()->getStorageEngine();
    auto indexBuildInfo =
        IndexBuildInfo(BSON("key" << BSON("a" << 1) << "name"
                                  << "a_1"
                                  << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                       "index-1",
                       engine);

    ASSERT_OK(indexer.init(operationContext(),
                           coll,
                           {indexBuildInfo},
                           MultiIndexBlock::kNoopOnInitFn,
                           MultiIndexBlock::InitMode::SteadyState,
                           boost::none));

    auto indexBuildIdent = ident::generateNewIndexBuildIdent(buildUUID);
    ASSERT_OK(indexer.insertAllDocumentsInCollection(operationContext(), getNSS()));

    // Collect every per-index resume-state record (key=2) written across the build and parse each
    // IndexStateInfo. Records written during the scan phase carry a `lastSpilledRecordId`, while
    // the initial seed (written before any spill) and the periodic load phase writes do not.
    auto isPerIndexKey = [](const auto& op) {
        return std::holds_alternative<int64_t>(op.key) && std::get<int64_t>(op.key) == 2;
    };
    size_t scanSpillWrites = 0;    // onSpill writes during the scan (carry lastSpilledRecordId)
    size_t seedAndLoadWrites = 0;  // seed + periodic load-phase writes (no lastSpilledRecordId)
    auto classify = [&](const std::vector<ResumeStateContainerInsertObserver::Op>& ops) {
        for (const auto& op : ops) {
            if (op.ident != indexBuildIdent || !isPerIndexKey(op)) {
                continue;
            }
            auto info =
                IndexStateInfo::parse(BSONObj(op.value.data()), IDLParserContext("IndexStateInfo"));
            if (info.getLastSpilledRecordId()) {
                ++scanSpillWrites;
            } else {
                ++seedAndLoadWrites;
            }
        }
    };
    classify(observer.inserts);
    classify(observer.updates);

    // The build spilled during the scan, so at least one onSpill write carries a
    // lastSpilledRecordId.
    EXPECT_GE(scanSpillWrites, 1);
    // 1 seed + 5 periodic load-phase writes (50 keys / interval 10), none of which carry a
    // lastSpilledRecordId.
    EXPECT_EQ(seedAndLoadWrites, 6);

    indexer.abortIndexBuild(operationContext(), coll, MultiIndexBlock::kNoopOnCleanUpFn);
}

TEST_F(MultiIndexBlockTest, NonSpillingPrimaryDrivenBuildDoesNotPersistLoadPhase) {
    unittest::ServerParameterGuard ffContainerWrites{"featureFlagContainerWrites", true};
    unittest::ServerParameterGuard ffPDIB{"featureFlagPrimaryDrivenIndexBuilds", true};
    unittest::ServerParameterGuard ffResumable{"featureFlagResumablePrimaryDrivenIndexBuilds",
                                               true};

    promoteMockReplCoordToPrimary(getServiceContext());

    auto indexer = getIndexer();
    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);
    CollectionWriter coll{operationContext(), &acq};

    // Builds an index over a single small document, which is not large enough to spill.
    auto handle =
        setUpKReplicatePrimaryDrivenBuild(operationContext(), indexer, acq, coll, getNSS());

    // Because the build never spilled, the persisted resume state must still be at the
    // scan phase (so a resume rescans the collection), not the load phase.
    auto& engine = *operationContext()->getServiceContext()->getStorageEngine();
    shard_role_details::getRecoveryUnit(operationContext())->abandonSnapshot();
    auto resumeInfo = index_builds::readAndParseResumeIndexInfo(
        &engine, operationContext(), handle.indexBuildIdent);
    ASSERT_TRUE(resumeInfo);
    EXPECT_EQ(resumeInfo->getPhase(), IndexBuildPhaseEnum::kCollectionScan);

    indexer->abortIndexBuild(operationContext(), coll, MultiIndexBlock::kNoopOnCleanUpFn);
}

TEST_F(MultiIndexBlockTest, NonSpillingPrimaryDrivenBuildSkipsPeriodicLoadResumeStateWrites) {
    unittest::ServerParameterGuard ffContainerWrites{"featureFlagContainerWrites", true};
    unittest::ServerParameterGuard ffPDIB{"featureFlagPrimaryDrivenIndexBuilds", true};
    unittest::ServerParameterGuard ffResumable{"featureFlagResumablePrimaryDrivenIndexBuilds",
                                               true};
    // A tiny resume-state interval would trigger periodic load-phase writes if the build spilled.
    unittest::ServerParameterGuard insertionBatchSize{
        "primaryDrivenIndexBuildIndexInsertionBatchSize", 5};
    unittest::ServerParameterGuard resumeStateInterval{
        "primaryDrivenIndexBuildLoadResumeStateWriteIntervalKeys", 10};

    promoteMockReplCoordToPrimary(getServiceContext());
    auto& observer = installResumeStateContainerObserver(operationContext());

    auto& indexer = *getIndexer();
    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);
    CollectionWriter coll{operationContext(), &acq};

    auto buildUUID = UUID::gen();
    indexer.setBuildUUID(buildUUID);
    indexer.setIndexBuildMethod(IndexBuildMethodEnum::kPrimaryDriven);
    indexer.setContainerWriteBehavior(ContainerWriteBehavior::kReplicate);
    indexer.setIsResumable(true);

    // Small documents under the default memory budget never spill the sorter.
    WriteUnitOfWork wuow{operationContext()};
    for (auto i = 0; i < 50; ++i) {
        ASSERT_OK(Helpers::insert(operationContext(), coll.get(), BSON("_id" << i << "a" << i)));
    }
    wuow.commit();

    auto& engine = *operationContext()->getServiceContext()->getStorageEngine();
    auto indexBuildInfo =
        IndexBuildInfo(BSON("key" << BSON("a" << 1) << "name"
                                  << "a_1"
                                  << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                       "index-1",
                       engine);

    ASSERT_OK(indexer.init(operationContext(),
                           coll,
                           {indexBuildInfo},
                           MultiIndexBlock::kNoopOnInitFn,
                           MultiIndexBlock::InitMode::SteadyState,
                           boost::none));

    auto indexBuildIdent = ident::generateNewIndexBuildIdent(buildUUID);
    ASSERT_OK(indexer.insertAllDocumentsInCollection(operationContext(), getNSS()));

    // The build never spilled, so the only container writes are the initial seed.
    EXPECT_EQ(observer.countInsertsForIdent(indexBuildIdent), 2);
    EXPECT_EQ(observer.countUpdatesForIdent(indexBuildIdent), 0);

    indexer.abortIndexBuild(operationContext(), coll, MultiIndexBlock::kNoopOnCleanUpFn);
}

TEST_F(MultiIndexBlockTest, LoadDoesNotPeriodicallyWriteWhenNotResumable) {
    unittest::ServerParameterGuard ffContainerWrites{"featureFlagContainerWrites", true};
    unittest::ServerParameterGuard ffPDIB{"featureFlagPrimaryDrivenIndexBuilds", true};
    unittest::ServerParameterGuard ffResumable{"featureFlagResumablePrimaryDrivenIndexBuilds",
                                               true};
    unittest::ServerParameterGuard insertionBatchSize{
        "primaryDrivenIndexBuildIndexInsertionBatchSize", 5};
    unittest::ServerParameterGuard resumeStateInterval{
        "primaryDrivenIndexBuildLoadResumeStateWriteIntervalKeys", 10};

    promoteMockReplCoordToPrimary(getServiceContext());
    auto& observer = installResumeStateContainerObserver(operationContext());

    auto& indexer = *getIndexer();
    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);
    CollectionWriter coll(operationContext(), &acq);

    auto buildUUID = UUID::gen();
    indexer.setBuildUUID(buildUUID);
    indexer.setIndexBuildMethod(IndexBuildMethodEnum::kPrimaryDriven);
    indexer.setContainerWriteBehavior(ContainerWriteBehavior::kReplicate);
    indexer.setIsResumable(false);

    WriteUnitOfWork wuow(operationContext());
    for (auto i = 0; i < 50; ++i) {
        ASSERT_OK(Helpers::insert(operationContext(), coll.get(), BSON("_id" << i << "a" << i)));
    }
    wuow.commit();

    auto& engine = *operationContext()->getServiceContext()->getStorageEngine();
    auto indexBuildInfo =
        IndexBuildInfo(BSON("key" << BSON("a" << 1) << "name"
                                  << "a_1"
                                  << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                       "index-1",
                       engine);

    ASSERT_OK(indexer.init(operationContext(),
                           coll,
                           {indexBuildInfo},
                           MultiIndexBlock::kNoopOnInitFn,
                           MultiIndexBlock::InitMode::SteadyState,
                           boost::none));

    auto indexBuildIdent = ident::generateNewIndexBuildIdent(buildUUID);
    ASSERT_OK(indexer.insertAllDocumentsInCollection(operationContext(), getNSS()));

    auto opsObserved = observer.countInsertsForIdent(indexBuildIdent) +
        observer.countUpdatesForIdent(indexBuildIdent);
    EXPECT_EQ(0U, opsObserved);

    indexer.abortIndexBuild(operationContext(), coll, MultiIndexBlock::kNoopOnCleanUpFn);
}

TEST_F(MultiIndexBlockTest, LastSpilledRecordIdIsNotPersistedDuringLoadPhase) {
    unittest::ServerParameterGuard ffContainerWrites{"featureFlagContainerWrites", true};
    unittest::ServerParameterGuard ffPDIB{"featureFlagPrimaryDrivenIndexBuilds", true};
    unittest::ServerParameterGuard ffResumable{"featureFlagResumablePrimaryDrivenIndexBuilds",
                                               true};
    unittest::ServerParameterGuard insertionBatchSize{
        "primaryDrivenIndexBuildIndexInsertionBatchSize", 5};
    unittest::ServerParameterGuard resumeStateInterval{
        "primaryDrivenIndexBuildLoadResumeStateWriteIntervalKeys", 10};

    auto prevMemLimitMB = maxIndexBuildMemoryUsageMegabytes.swap(1);
    ON_BLOCK_EXIT([prevMemLimitMB] { maxIndexBuildMemoryUsageMegabytes.store(prevMemLimitMB); });

    promoteMockReplCoordToPrimary(getServiceContext());
    auto& observer = installResumeStateContainerObserver(operationContext());

    auto& indexer = *getIndexer();
    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);
    CollectionWriter coll{operationContext(), &acq};

    auto buildUUID = UUID::gen();
    indexer.setBuildUUID(buildUUID);
    indexer.setIndexBuildMethod(IndexBuildMethodEnum::kPrimaryDriven);
    indexer.setContainerWriteBehavior(ContainerWriteBehavior::kReplicate);
    indexer.setIsResumable(true);

    WriteUnitOfWork wuow{operationContext()};
    std::string val(32 * 1024, 'a');
    for (auto i = 0; i < 50; ++i) {
        ASSERT_OK(Helpers::insert(operationContext(), coll.get(), BSON("_id" << i << "a" << val)));
    }
    wuow.commit();

    auto indexBuildInfo =
        IndexBuildInfo(BSON("key" << BSON("a" << 1) << "name"
                                  << "a_1"
                                  << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                       "index-1",
                       *operationContext()->getServiceContext()->getStorageEngine());

    ASSERT_OK(indexer.init(operationContext(),
                           coll,
                           {indexBuildInfo},
                           MultiIndexBlock::kNoopOnInitFn,
                           MultiIndexBlock::InitMode::SteadyState,
                           boost::none));

    auto indexBuildIdent = ident::generateNewIndexBuildIdent(buildUUID);
    ASSERT_OK(indexer.insertAllDocumentsInCollection(operationContext(), getNSS()));

    // The IndexBuildMetadata lives at key=1 and the per-index IndexStateInfo lives at key=2.
    // They are written within a single WUOW, so they appear adjacent in the observer's per-vector
    // capture. Pair them up to recover the (phase, IndexStateInfo) tuples this test is checking.
    std::vector<IndexStateInfo> scanStates;
    std::vector<IndexStateInfo> loadStates;
    boost::optional<IndexBuildPhaseEnum> currentPhase;
    auto pairWrites = [&](const auto& ops) {
        for (auto&& op : ops) {
            if (op.ident != indexBuildIdent) {
                continue;
            }
            const auto* keyPtr = std::get_if<int64_t>(&op.key);
            if (!keyPtr) {
                continue;
            }
            BSONObj bson{op.value.data()};
            if (*keyPtr == 1) {
                currentPhase =
                    IndexBuildMetadata::parse(bson, IDLParserContext{"IndexBuildMetadata"})
                        .getPhase();
            } else if (*keyPtr == 2 && currentPhase) {
                auto state = IndexStateInfo::parse(bson, IDLParserContext{"IndexStateInfo"});
                switch (*currentPhase) {
                    case IndexBuildPhaseEnum::kCollectionScan:
                        scanStates.push_back(std::move(state));
                        break;
                    case IndexBuildPhaseEnum::kBulkLoad:
                        loadStates.push_back(std::move(state));
                        break;
                    case IndexBuildPhaseEnum::kInitialized:
                    case IndexBuildPhaseEnum::kDrainWrites:
                        ADD_FAILURE()
                            << "Unexpected index build phase: " << idl::serialize(*currentPhase);
                        break;
                }
            }
        }
    };
    pairWrites(observer.inserts);
    pairWrites(observer.updates);

    EXPECT_FALSE(scanStates.empty());
    EXPECT_FALSE(loadStates.empty());

    // At least one scan-phase record must carry `lastSpilledRecordId` — the seed itself is
    // written when transitioning to the scan phase but before any spill, so it carries no
    // `lastSpilledRecordId`. Spills during the scan must have it set.
    EXPECT_TRUE(std::any_of(scanStates.begin(), scanStates.end(), [](const auto& state) {
        return state.getLastSpilledRecordId().has_value();
    }));
    for (const auto& state : loadStates) {
        EXPECT_FALSE(state.getLastSpilledRecordId());
    }

    indexer.abortIndexBuild(operationContext(), coll, MultiIndexBlock::kNoopOnCleanUpFn);
}

// appendBuildInfo() and getPhase() are called by other threads (e.g. listIndexes) while the index
// build thread changes phase. Run with TSAN to detect unsynchronized access to the build state.
TEST_F(MultiIndexBlockTest, ConcurrentPhaseChange) {
    auto indexer = getIndexer();
    auto storageEngine = operationContext()->getServiceContext()->getStorageEngine();
    const auto indexSpec = BSON("key" << BSON("a" << 1)   //
                                      << "name" << "a_1"  //
                                      << "v" << static_cast<int>(IndexConfig::kLatestIndexVersion));
    auto indexBuildInfo = IndexBuildInfo(indexSpec, "index-1", *storageEngine);

    {
        auto acq =
            acquireCollection(operationContext(),
                              CollectionAcquisitionRequest::fromOpCtx(
                                  operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                              MODE_X);
        {
            CollectionWriter coll(operationContext(), &acq);
            WriteUnitOfWork wuow(operationContext());
            ASSERT_OK(indexer
                          ->init(operationContext(),
                                 coll,
                                 {indexBuildInfo},
                                 MultiIndexBlock::kNoopOnInitFn,
                                 MultiIndexBlock::InitMode::SteadyState,
                                 boost::none)
                          .getStatus());
            wuow.commit();
        }

        WriteUnitOfWork wuow(operationContext());
        for (int i = 0; i < 100; ++i) {
            ASSERT_OK(Helpers::insert(
                operationContext(), acq.getCollectionPtr(), BSON("_id" << i << "a" << i)));
        }
        wuow.commit();
    }

    Atomic<bool> buildFinished{false};
    unittest::Barrier bar(2);
    unittest::JoinThread builder([&] {
        bar.countDownAndWait();
        ThreadClient tc(getServiceContext()->getService());
        auto opCtx = tc->makeOperationContext();
        ON_BLOCK_EXIT([&] { buildFinished.store(true); });

        ASSERT_OK(indexer->insertAllDocumentsInCollection(opCtx.get(), getNSS()));

        auto acq = acquireCollection(opCtx.get(),
                                     CollectionAcquisitionRequest::fromOpCtx(
                                         opCtx.get(), getNSS(), AcquisitionPrerequisites::kWrite),
                                     MODE_IX);
        ASSERT_OK(indexer->drainBackgroundWrites(opCtx.get(),
                                                 RecoveryUnit::ReadSource::kNoTimestamp,
                                                 IndexBuildInterceptor::DrainYieldPolicy::kNoYield,
                                                 IndexBuildInterceptor::DrainPhase::kFinal));
    });

    bar.countDownAndWait();
    while (!buildFinished.load()) {
        BSONObjBuilder bob;
        indexer->appendBuildInfo(&bob);
        static_cast<void>(indexer->getPhase());
    }
    builder.join();

    ASSERT_EQ(indexer->getPhase(), IndexBuildPhaseEnum::kDrainWrites);

    auto acq =
        acquireCollection(operationContext(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              operationContext(), getNSS(), AcquisitionPrerequisites::kWrite),
                          MODE_X);
    CollectionWriter coll(operationContext(), &acq);
    WriteUnitOfWork wuow(operationContext());
    ASSERT_OK(indexer->commit(operationContext(),
                              coll.getWritableCollection(operationContext()),
                              MultiIndexBlock::kNoopOnCreateEachFn,
                              MultiIndexBlock::kNoopOnCommitFn));
    wuow.commit();
}

TEST(PrimaryDrivenIndexBuildKnobs, BulkLoadThrottleRateIsUnsetByDefault) {
    ASSERT_EQ(index_builds::primary_driven::bulkLoadPhaseContainerWriteMBperSec.load(), 0);
}

// Tests that the bulk load phase of a primary-driven index build is throttled correctly.
class MultiIndexBlockBulkLoadThrottleTest : public MultiIndexBlockTest {
protected:
    static constexpr auto kErrorMargin = Milliseconds(100);

    void setUp() override {
        MultiIndexBlockTest::setUp();
        _containerWritesEnabled.emplace("featureFlagContainerWrites", true);
        _pdibEnabled.emplace("featureFlagPrimaryDrivenIndexBuilds", true);
        static_cast<repl::ReplicationCoordinatorMock*>(
            repl::ReplicationCoordinator::get(getServiceContext()))
            ->alwaysAllowWrites(true);
        // One key per batch, and a yield after every key, ensuring that the throttling mechanism is
        // exercised.
        _yieldIterations.emplace("internalIndexBuildBulkLoadYieldIterations", 1);
        _batchSize.emplace("primaryDrivenIndexBuildIndexInsertionBatchSize", 1);
        _rate.emplace("primaryDrivenIndexBuildBulkLoadPhaseContainerWriteMBperSec", 0);
    }

    void setRate(int mbPerSec) {
        index_builds::primary_driven::bulkLoadPhaseContainerWriteMBperSec.store(mbPerSec);
    }

    /**
     * Inserts 'numDocs' documents, builds 'numIndexes' indexes over them, and reports how long the
     * build took into 'elapsed'.
     */
    void setUpBuild(int numDocs,
                    int numIndexes,
                    ContainerWriteBehavior behavior = ContainerWriteBehavior::kReplicate,
                    IndexBuildMethodEnum method = IndexBuildMethodEnum::kPrimaryDriven) {
        auto* opCtx = operationContext();
        auto* indexer = getIndexer();
        indexer->setBuildUUID(UUID::gen());
        indexer->setIndexBuildMethod(method);
        indexer->setContainerWriteBehavior(behavior);

        auto acq = acquireCollection(opCtx,
                                     CollectionAcquisitionRequest::fromOpCtx(
                                         opCtx, getNSS(), AcquisitionPrerequisites::kWrite),
                                     MODE_X);
        CollectionWriter coll(opCtx, &acq);

        {
            WriteUnitOfWork wuow(opCtx);
            for (int i = 0; i < numDocs; i++) {
                ASSERT_OK(
                    Helpers::insert(opCtx, coll.get(), BSON("_id" << i << "a" << i << "b" << i)));
            }
            wuow.commit();
        }

        auto* storageEngine = opCtx->getServiceContext()->getStorageEngine();
        std::vector<IndexBuildInfo> indexBuildInfos;
        const std::array<std::string, 2> fields{"a", "b"};
        ASSERT_LTE(numIndexes, static_cast<int>(fields.size()));
        for (int i = 0; i < numIndexes; i++) {
            indexBuildInfos.emplace_back(
                BSON("key" << BSON(fields[i] << 1) << "name" << (fields[i] + "_1") << "v"
                           << static_cast<int>(IndexConfig::kLatestIndexVersion)),
                std::string("index-") + std::to_string(i + 1),
                *storageEngine);
        }

        ASSERT_OK(indexer->init(opCtx,
                                coll,
                                indexBuildInfos,
                                MultiIndexBlock::kNoopOnInitFn,
                                MultiIndexBlock::InitMode::SteadyState,
                                boost::none));
    }

    /**
     * Cleans up the build set up above, which has to happen before ~MultiIndexBlock().
     */
    void cleanUpBuild() {
        auto* opCtx = operationContext();
        opCtx->runWithoutInterruptionExceptAtGlobalShutdown([&] {
            auto acq = acquireCollection(opCtx,
                                         CollectionAcquisitionRequest::fromOpCtx(
                                             opCtx, getNSS(), AcquisitionPrerequisites::kWrite),
                                         MODE_X);
            CollectionWriter coll(opCtx, &acq);
            getIndexer()->abortIndexBuild(opCtx, coll, MultiIndexBlock::kNoopOnCleanUpFn);
        });
    }

    /**
     * Runs a build over 'numDocs' documents with 'numIndexes' indexes and reports how long the scan
     * and bulk load took into 'elapsed'.
     */
    void timeBuild(int numDocs,
                   int numIndexes,
                   Milliseconds* elapsed,
                   ContainerWriteBehavior behavior = ContainerWriteBehavior::kReplicate,
                   IndexBuildMethodEnum method = IndexBuildMethodEnum::kPrimaryDriven) {
        setUpBuild(numDocs, numIndexes, behavior, method);

        // insertAllDocumentsInCollection runs the collection scan and the bulk load phase, which is
        // the phase that we are timing.
        Timer timer;
        ASSERT_OK(getIndexer()->insertAllDocumentsInCollection(operationContext(), getNSS()));
        *elapsed = duration_cast<Milliseconds>(timer.elapsed());

        cleanUpBuild();
    }

private:
    boost::optional<unittest::ServerParameterGuard> _containerWritesEnabled;
    boost::optional<unittest::ServerParameterGuard> _pdibEnabled;
    boost::optional<unittest::ServerParameterGuard> _yieldIterations;
    boost::optional<unittest::ServerParameterGuard> _batchSize;
    boost::optional<unittest::ServerParameterGuard> _rate;
};

// A zero rate does not pace anything, even though the failpoint below charges every key as 512KB.
TEST_F(MultiIndexBlockBulkLoadThrottleTest, ZeroRateDoesNotThrottle) {
    FailPointEnableBlock fp("fixedCursorDataSizeOf512KBForDataThrottle");
    setRate(0);

    Milliseconds elapsed{0};
    timeBuild(/*numDocs=*/10, /*numIndexes=*/1, &elapsed);
    ASSERT_LT(elapsed, Seconds(1));
}

// Interrupting a build while it is waiting on the throttle must abort the build, not crash the
// process.
TEST_F(MultiIndexBlockBulkLoadThrottleTest, InterruptDuringThrottleWaitAbortsBuild) {
    // Every charge counts as 2MB, so a single key exceeds the 1MB/s throttle rate and should
    // trigger a wait of at least a second.
    FailPointEnableBlock fp("fixedCursorDataSizeOf2MBForDataThrottle");
    setRate(1);

    // Stop the collection scan from yielding by setting the yield parameters to very high numbers.
    unittest::ServerParameterGuard scanYieldIterations{"internalQueryExecYieldIterations", 1000};
    unittest::ServerParameterGuard scanYieldPeriod{"internalQueryExecYieldPeriodMS", 60000};

    setUpBuild(/*numDocs=*/2, /*numIndexes=*/1);

    // Set a deadline of half a second for the operation context that the index build will run on,
    // meaning the operation should be killed before the index build completes.
    operationContext()->setDeadlineAfterNowBy(Milliseconds(500), ErrorCodes::MaxTimeMSExpired);

    const auto status = getIndexer()->insertAllDocumentsInCollection(operationContext(), getNSS());
    const auto yields = CurOp::get(operationContext())->numYields();

    cleanUpBuild();

    ASSERT_EQ(status.code(), ErrorCodes::MaxTimeMSExpired);

    // Verify that we yielded, which should only come from the bulk phase, to verify that we were
    // interrupted while throttling.
    ASSERT_GTE(yields, 1);
}

TEST_F(MultiIndexBlockBulkLoadThrottleTest, NonReplicatingBuildIsNotThrottled) {
    FailPointEnableBlock fp("fixedCursorDataSizeOf512KBForDataThrottle");
    setRate(1);

    Milliseconds elapsed{0};
    timeBuild(/*numDocs=*/10,
              /*numIndexes=*/1,
              &elapsed,
              ContainerWriteBehavior::kDoNotReplicate);
    ASSERT_LT(elapsed, Seconds(1));
}

TEST_F(MultiIndexBlockBulkLoadThrottleTest, NonZeroRateThrottlesBulkLoad) {
    FailPointEnableBlock fp("fixedCursorDataSizeOf512KBForDataThrottle");
    setRate(1);

    Milliseconds elapsed{0};
    timeBuild(/*numDocs=*/10, /*numIndexes=*/1, &elapsed);
    // Generate 10 keys, each 512KB, for a total of 5MB. At a rate of 1MB/s, the build should take
    // about five seconds.
    ASSERT_GTE(elapsed, Seconds(3) - kErrorMargin);
}

// The rate applies to the build, not to each index in it: trying to build twice the number keys
// with the same throttle rate as the test above should take about twice as long.
TEST_F(MultiIndexBlockBulkLoadThrottleTest, RateAppliesToTheWholeBuildNotEachIndex) {
    FailPointEnableBlock fp("fixedCursorDataSizeOf512KBForDataThrottle");
    setRate(1);

    Milliseconds elapsed{0};
    timeBuild(/*numDocs=*/10, /*numIndexes=*/2, &elapsed);
    // 20 keys at 512KB each is 10MB. At a rate of 1MB/s, the build should take
    // about ten seconds.
    ASSERT_GTE(elapsed, Seconds(10) - kErrorMargin);
}

}  // namespace
}  // namespace mongo
