// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/base/status.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/record_id_helpers.h"
#include "mongo/db/repl/apply_ops_command_info.h"
#include "mongo/db/repl/internode_validation_hash_utils.h"
#include "mongo/db/repl/internode_validation_metrics.h"
#include "mongo/db/repl/oplog.h"
#include "mongo/db/repl/oplog_applier_impl_test_fixture.h"
#include "mongo/db/repl/oplog_entry.h"
#include "mongo/db/repl/oplog_entry_or_grouped_inserts.h"
#include "mongo/db/repl/oplog_entry_test_helpers.h"
#include "mongo/db/repl/repl_server_parameters_gen.h"
#include "mongo/db/repl/repl_settings.h"
#include "mongo/db/repl/replication_coordinator.h"
#include "mongo/db/repl/replication_coordinator_mock.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_enabled.h"
#include "mongo/db/rss/replicated_storage_service.h"
#include "mongo/db/rss/stub_persistence_provider.h"
#include "mongo/db/server_options.h"
#include "mongo/db/server_parameter.h"
#include "mongo/db/session/logical_session_id_helpers.h"
#include "mongo/db/shard_role/shard_catalog/clustered_collection_util.h"
#include "mongo/db/shard_role/shard_catalog/collection_options.h"
#include "mongo/db/storage/storage_engine.h"
#include "mongo/db/topology/cluster_role.h"
#include "mongo/db/update/document_diff_calculator.h"
#include "mongo/db/update/update_oplog_entry_serialization.h"
#include "mongo/idl/idl_parser.h"
#include "mongo/otel/metrics/metric_names.h"
#include "mongo/otel/metrics/metrics_test_util.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/hex.h"
#include "mongo/util/scopeguard.h"

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mongo {
namespace repl {
namespace {

using otel::metrics::MetricNames;
using otel::metrics::OtelMetricsCapturer;

// The log emitted for every mismatch, whether the node goes on to abort or to continue.
constexpr int32_t kMismatchLogId = 12882800;
// The log emitted when a mismatch that would have been fatal is survived because the node is still
// starting up.
constexpr int32_t kContinuingStartupLogId = 13445800;
// The 'fieldLevelDiff' logged when the two documents the diff is taken over are identical.
constexpr std::string_view kEmptyFieldLevelDiff = "{}";
// The 'fieldLevelDiff' logged for deletes, where no diff can be derived.
constexpr std::string_view kNoFieldLevelDiff = "<not derivable>";
// The image logged where the operation has none: the pre-image of an insert, and the post-image of
// a delete.
constexpr std::string_view kNoImage = "<not applicable>";

/**
 * Returns the hash-mismatch counter that mismatches of 'opType' feed.
 */
otel::metrics::MetricName mismatchCounterName(OpTypeEnum opType) {
    switch (opType) {
        case OpTypeEnum::kInsert:
            return MetricNames::kInternodeConsistencyHashMismatchInsert;
        case OpTypeEnum::kUpdate:
            return MetricNames::kInternodeConsistencyHashMismatchUpdate;
        case OpTypeEnum::kDelete:
            return MetricNames::kInternodeConsistencyHashMismatchDelete;
        default:
            MONGO_UNREACHABLE;
    }
}

/**
 * Returns 'entry' with the per-document validation hash 'hash' attached. Used for the entries a
 * primary would log for a clustered collection, which carry no 'rid' field.
 */
OplogEntry withValidationHash(const OplogEntry& entry, CollectionHash hash) {
    BSONObjBuilder builder;
    builder.appendElements(entry.getEntry().toBSON());
    builder.append("m", BSON("h" << hash));
    return {DurableOplogEntry(builder.obj())};
}

constexpr std::string_view kBucketTimeField = "t";
const Date_t kBucketTime = Date_t::fromMillisSinceEpoch(1000);

/**
 * Returns a time-series bucket document holding one measurement per entry of 'values', in the shape
 * the bucket catalog writes: an OID '_id', a 'control' summary and a column-per-field 'data'
 * subobject.
 */
BSONObj makeBucketDoc(const OID& id, const std::vector<int>& values) {
    invariant(!values.empty());
    BSONObjBuilder timeColumn;
    BSONObjBuilder valueColumn;
    for (size_t i = 0; i < values.size(); i++) {
        const std::string index = std::to_string(i);
        timeColumn.append(index, kBucketTime);
        valueColumn.append(index, values[i]);
    }
    const auto [minValue, maxValue] = std::minmax_element(values.begin(), values.end());
    return BSON("_id" << id << "control"
                      << BSON("version"
                              << 1 << "min"
                              << BSON(kBucketTimeField << kBucketTime << "x" << *minValue) << "max"
                              << BSON(kBucketTimeField << kBucketTime << "x" << *maxValue))
                      << "data"
                      << BSON(kBucketTimeField << timeColumn.obj() << "x" << valueColumn.obj()));
}

TEST(InternodeValidationMetricsTest, MismatchCountersStartAtZero) {
    OtelMetricsCapturer capturer;
    if (!OtelMetricsCapturer::canReadMetrics()) {
        return;
    }

    for (const auto& name : {MetricNames::kInternodeConsistencyHashMismatchInsert,
                             MetricNames::kInternodeConsistencyHashMismatchUpdate,
                             MetricNames::kInternodeConsistencyHashMismatchDelete}) {
        EXPECT_EQ(capturer.readInt64Counter(name), 0);
    }
}

TEST(InternodeValidationMetricsTest, MismatchCountersIncrementPerOpType) {
    OtelMetricsCapturer capturer;
    if (!OtelMetricsCapturer::canReadMetrics()) {
        return;
    }

    incrementDocumentHashMismatchCount(OpTypeEnum::kInsert);
    incrementDocumentHashMismatchCount(OpTypeEnum::kInsert);
    incrementDocumentHashMismatchCount(OpTypeEnum::kUpdate);
    incrementDocumentHashMismatchCount(OpTypeEnum::kDelete);

    EXPECT_EQ(capturer.readInt64Counter(MetricNames::kInternodeConsistencyHashMismatchInsert), 2);
    EXPECT_EQ(capturer.readInt64Counter(MetricNames::kInternodeConsistencyHashMismatchUpdate), 1);
    EXPECT_EQ(capturer.readInt64Counter(MetricNames::kInternodeConsistencyHashMismatchDelete), 1);
}

/**
 * End-to-end tests that exercise the per-document hash check.
 */
class VerifyValidationHashTest : public OplogApplierImplTest {
protected:
    void setUp() override {
        OplogApplierImplTest::setUp();
        _nss = NamespaceString::createNamespaceString_forTest("test.verifyValidationHash");
        createCollection(_opCtx.get(), _nss, {});
        _uuid = getCollectionUUID(_opCtx.get(), _nss);

        // An unsupported collection (without replicated record IDs). With
        // featureFlagRecordIdsReplicated enabled, collections default to recordIdsReplicated:true,
        // so we must force it off at creation time to get a genuinely unsupported collection.
        _plainNss = NamespaceString::createNamespaceString_forTest("test.plainCollection");
        {
            FailPointEnableBlock overrideRecordIds("overrideRecordIdsReplicatedFalse");
            createCollection(_opCtx.get(), _plainNss, {});
        }

        // A supported collection that does not have replicated record IDs: a clustered
        // collection's record id is derived from its document instead.
        _clusteredNss = NamespaceString::createNamespaceString_forTest("test.clusteredCollection");
        {
            CollectionOptions options;
            options.clusteredIndex = clustered_util::makeDefaultClusteredIdIndex();
            createCollection(_opCtx.get(), _clusteredNss, options);
        }
        _clusteredUuid = getCollectionUUID(_opCtx.get(), _clusteredNss);

        // A clustered collection with a default collator. Deriving a record id from a string _id
        // has to apply the collation, so this is the case where a derivation that ignored it would
        // land on the wrong record.
        _collatedNss = NamespaceString::createNamespaceString_forTest("test.collatedClustered");
        {
            CollectionOptions options;
            options.clusteredIndex = clustered_util::makeDefaultClusteredIdIndex();
            options.collation = BSON("locale" << "en" << "strength" << 2);
            createCollection(_opCtx.get(), _collatedNss, options);
        }

        _timeseriesNss = NamespaceString::createNamespaceString_forTest("test.ts");
        {
            CollectionOptions options;
            options.timeseries = TimeseriesOptions(std::string{kBucketTimeField});
            options.clusteredIndex = clustered_util::makeDefaultClusteredIdIndex();
            createCollection(_opCtx.get(), _timeseriesNss, options);
        }
        _timeseriesUuid = getCollectionUUID(_opCtx.get(), _timeseriesNss);
    }

    /**
     * Helper function used for testing shouldVerifyValidationHash. It constructs a minimal insert
     * oplog entry with the given hash (if any) and calls shouldVerifyValidationHash, passing a
     * CollectionPtr acquired from the catalog so its areRecordIdsReplicated() predicate is
     * evaluated against the acquired collection's actual metadata.
     */
    bool shouldVerify(OperationContext* opCtx,
                      const NamespaceString& nss,
                      OplogApplication::Mode mode,
                      boost::optional<CollectionHash> h) {
        const RecordId rid(1);
        const BSONObj doc = BSON("_id" << 1);
        const OplogEntry op = h
            ? makeInsertOplogEntryWithRecordIdAndHash(nextOpTime(), nss, _uuid, doc, rid, *h)
            : makeInsertOplogEntryWithRecordId(nextOpTime(), nss, _uuid, doc, rid);

        return shouldVerifyFor(opCtx, nss, mode, op);
    }

    /**
     * Calls shouldVerifyValidationHash for 'op', passing a CollectionPtr acquired from the catalog
     * so its collection predicates are evaluated against the acquired collection's actual
     * metadata.
     */
    bool shouldVerifyFor(OperationContext* opCtx,
                         const NamespaceString& nss,
                         OplogApplication::Mode mode,
                         const OplogEntry& op) {
        auto coll = acquireCollection(
            opCtx,
            CollectionAcquisitionRequest::fromOpCtx(opCtx, nss, AcquisitionPrerequisites::kRead),
            MODE_IS);
        return shouldVerifyValidationHash(opCtx, coll.getCollectionPtr(), mode, op);
    }

    /**
     * Asserts that '_nss' holds exactly 'expected' at 'rid'.
     */
    void assertDocumentIs(const RecordId& rid, const BSONObj& expected) {
        ASSERT_TRUE(documentExistsAtRecordId(_opCtx.get(), _nss, rid));
        ASSERT_BSONOBJ_EQ(expected, *documentAtRecordId(_opCtx.get(), _nss, rid));
    }

    /**
     * Asserts that '_nss' holds no document at 'rid'.
     */
    void assertNoDocumentAt(const RecordId& rid) {
        EXPECT_FALSE(documentExistsAtRecordId(_opCtx.get(), _nss, rid));
    }

    /**
     * Returns 'hash' with a bit flipped, standing in for a hash this node disagrees with.
     */
    static CollectionHash corrupt(CollectionHash hash) {
        return hash ^ CollectionHash { 1 };
    }

    /**
     * One non-fatal mismatch log line, as expected by assertOnlyLogsMismatches().
     */
    struct ExpectedMismatch {
        CollectionHash expectedHash;
        CollectionHash actualHash;
        std::string_view opType;
        std::string fieldLevelDiff;
        // The images the hash was taken over and their individual hashes. An operation that has no
        // image on one side logs 'kNoImage' and no hash for it.
        std::string preImage;
        std::string postImage;
        boost::optional<CollectionHash> preImageHash;
        boost::optional<CollectionHash> postImageHash;
    };

    /**
     * The mismatch expected from an insert of 'doc' whose hash was corrupted. An insert hashes only
     * the document it inserts, so that document is the whole of the recomputed hash.
     */
    static ExpectedMismatch insertMismatch(const BSONObj& doc) {
        const CollectionHash actualHash = computeDocValidationHash(doc);
        return {.expectedHash = corrupt(actualHash),
                .actualHash = actualHash,
                .opType = "i",
                .fieldLevelDiff = std::string{kEmptyFieldLevelDiff},
                .preImage = std::string{kNoImage},
                .postImage = doc.toString(),
                .postImageHash = actualHash};
    }

    /**
     * The mismatch expected from a delete of 'doc' whose hash was corrupted. A delete hashes only
     * the document it removes, so that document is the whole of the recomputed hash.
     */
    static ExpectedMismatch deleteMismatch(const BSONObj& doc) {
        const CollectionHash actualHash = computeDocValidationHash(doc);
        return {.expectedHash = corrupt(actualHash),
                .actualHash = actualHash,
                .opType = "d",
                .fieldLevelDiff = std::string{kNoFieldLevelDiff},
                .preImage = doc.toString(),
                .postImage = std::string{kNoImage},
                .preImageHash = actualHash};
    }

    /**
     * The mismatch expected from an update whose hash was corrupted. 'preImage' is what this node
     * held, which is what the logged field-level diff is taken against. Both images are hashed and
     * XOR-ed together, so both are reported along with their component hashes.
     */
    static ExpectedMismatch updateMismatch(const BSONObj& preImage, const BSONObj& postImage) {
        const CollectionHash preImageHash = computeDocValidationHash(preImage);
        const CollectionHash postImageHash = computeDocValidationHash(postImage);
        return {.expectedHash = corrupt(preImageHash ^ postImageHash),
                .actualHash = preImageHash ^ postImageHash,
                .opType = "u",
                .fieldLevelDiff = doc_diff::computeInlineDiff(preImage, postImage)->toString(),
                .preImage = preImage.toString(),
                .postImage = postImage.toString(),
                .preImageHash = preImageHash,
                .postImageHash = postImageHash};
    }

    /**
     * Moves this node into 'state', which the mismatch handling reads to tell a node that is still
     * starting up from one that has reached steady state.
     */
    void setMemberState(MemberState::MS state) {
        ASSERT_OK(ReplicationCoordinator::get(_opCtx.get())->setFollowerMode(MemberState(state)));
    }

    /**
     * Returns the hash-mismatch counter for 'opType'.
     */
    static int64_t readMismatchCounter(OtelMetricsCapturer& capturer, OpTypeEnum opType) {
        return capturer.readInt64Counter(mismatchCounterName(opType));
    }

    /**
     * Asserts that the per-op-type hash-mismatch counters account for exactly the mismatches in
     * 'expected'.
     */
    static void assertMismatchCounters(OtelMetricsCapturer& capturer,
                                       const std::vector<ExpectedMismatch>& expected) {
        if (!OtelMetricsCapturer::canReadMetrics()) {
            return;
        }

        for (const auto opType : {OpTypeEnum::kInsert, OpTypeEnum::kUpdate, OpTypeEnum::kDelete}) {
            const std::string_view serializedOpType = idl::serialize(opType);
            const int64_t mismatchesOfOpType =
                std::count_if(expected.begin(), expected.end(), [&](const ExpectedMismatch& m) {
                    return m.opType == serializedOpType;
                });
            EXPECT_EQ(readMismatchCounter(capturer, opType), mismatchesOfOpType)
                << "opType: " << serializedOpType;
        }
    }

    /**
     * Applies 'applyOps' with log capture active and asserts that it succeeded having reported
     * exactly one mismatch log line per entry of 'expected', and no others. Also asserts that the
     * per-op-type hash-mismatch counters agree with 'expected'.
     */
    template <typename ApplyFn>
    void assertOnlyLogsMismatches(ApplyFn&& applyOps,
                                  const std::vector<ExpectedMismatch>& expected) {
        // Constructing the capturer resets the counters, so it has to come before 'applyOps'.
        OtelMetricsCapturer capturer;
        unittest::LogCaptureGuard logs;
        ASSERT_OK(applyOps());
        logs.stop();

        for (const auto& mismatch : expected) {
            BSONObjBuilder attr;
            attr.append("expectedHash", mismatch.expectedHash.toString());
            attr.append("actualHash", mismatch.actualHash.toString());
            // An operation with no image on one side logs no hash for that side, so the attribute
            // is only expected where there is an image to have hashed.
            if (mismatch.preImageHash) {
                attr.append("preImageHash", mismatch.preImageHash->toString());
            }
            if (mismatch.postImageHash) {
                attr.append("postImageHash", mismatch.postImageHash->toString());
            }
            attr.append("preImage", mismatch.preImage);
            attr.append("postImage", mismatch.postImage);
            attr.append("opType", mismatch.opType);
            attr.append("fieldLevelDiff", mismatch.fieldLevelDiff);

            EXPECT_EQ(logs.countBSONContainingSubset(
                          BSON("id" << kMismatchLogId << "attr" << attr.obj())),
                      1)
                << "opType: " << mismatch.opType
                << ", expectedHash: " << mismatch.expectedHash.toString();
        }
        EXPECT_EQ(logs.countBSONContainingSubset(BSON("id" << kMismatchLogId)), expected.size());

        assertMismatchCounters(capturer, expected);
    }

    /**
     * Inserts 'doc' into '_clusteredNss' through the applier. The entry carries no hash, so nothing
     * is verified.
     */
    void insertClusteredDocument(const BSONObj& doc) {
        ASSERT_OK(runOpSteadyState(makeInsertDocumentOplogEntry(nextOpTime(), _clusteredNss, doc)));
    }

    /**
     * Returns what '_clusteredNss' holds at the record id derived from 'idObj'.
     */
    boost::optional<BSONObj> clusteredDocumentFor(const BSONObj& idObj) {
        return documentAtRecordId(
            _opCtx.get(), _clusteredNss, record_id_helpers::keyForElem(idObj.firstElement()));
    }

    /**
     * Asserts that '_clusteredNss' holds exactly 'expected' for 'idObj'.
     */
    void assertClusteredDocumentIs(const BSONObj& idObj, const BSONObj& expected) {
        const auto stored = clusteredDocumentFor(idObj);
        ASSERT_TRUE(stored.has_value());
        ASSERT_BSONOBJ_EQ(expected, *stored);
    }

    /**
     * Inserts 'bucket' into '_timeseriesNss' through the applier. The entry carries no hash, so
     * nothing is verified.
     */
    void insertBucketDocument(const BSONObj& bucket) {
        ASSERT_OK(
            runOpSteadyState(makeInsertDocumentOplogEntry(nextOpTime(), _timeseriesNss, bucket)));
    }

    /**
     * Returns what '_timeseriesNss' holds at the record id derived from the bucket id 'id'.
     */
    boost::optional<BSONObj> bucketDocumentFor(const OID& id) {
        return documentAtRecordId(_opCtx.get(), _timeseriesNss, record_id_helpers::keyForOID(id));
    }

    /**
     * Asserts that '_timeseriesNss' holds exactly 'expected' for the bucket id 'id'.
     */
    void assertBucketDocumentIs(const OID& id, const BSONObj& expected) {
        const auto stored = bucketDocumentFor(id);
        ASSERT_TRUE(stored.has_value());
        ASSERT_BSONOBJ_EQ(expected, *stored);
    }

    NamespaceString _nss;
    NamespaceString _plainNss;
    NamespaceString _clusteredNss;
    NamespaceString _timeseriesNss;
    NamespaceString _collatedNss;
    UUID _uuid = UUID::gen();
    UUID _clusteredUuid = UUID::gen();
    UUID _timeseriesUuid = UUID::gen();

    unittest::ServerParameterGuard _recordIdsReplicatedFlag{"featureFlagRecordIdsReplicated", true};
    unittest::ServerParameterGuard _validationFlag{
        "featureFlagContinuousInternodeValidationPerDocument", true};

    /**
     * Exercises the grouped inserts path in the oplog applier. It takes a vector of
     * ApplierOperation objects and applies them together as a grouped insert in steady-state
     * secondary mode, using the oplog applier wrapper function.
     */
    Status applyGroupedInsertsSteadyState(std::vector<ApplierOperation>& ops) {
        return _applyOplogEntryOrGroupedInsertsWrapper(
            _opCtx.get(),
            OplogEntryOrGroupedInserts(ops.begin(), ops.end()),
            OplogApplication::Mode::kSecondary);
    }
};

TEST_F(VerifyValidationHashTest, MatchingHashAppliesCleanly) {
    const RecordId rid(1);
    const BSONObj doc = BSON("_id" << 1 << "x" << 100);
    const CollectionHash hash = computeDocValidationHash(doc);

    OplogEntry op =
        makeInsertOplogEntryWithRecordIdAndHash(nextOpTime(), _nss, _uuid, doc, rid, hash);
    ASSERT_OK(runOpSteadyState(op));

    ASSERT_TRUE(documentExistsAtRecordId(_opCtx.get(), _nss, rid));
    ASSERT_BSONOBJ_EQ(doc, *documentAtRecordId(_opCtx.get(), _nss, rid));
}

// A hash this node agrees with leaves the mismatch counters alone.
TEST_F(VerifyValidationHashTest, MatchingHashLeavesMismatchCountersAtZero) {
    const RecordId rid(1);
    const BSONObj doc = BSON("_id" << 1 << "x" << 100);

    OplogEntry op = makeInsertOplogEntryWithRecordIdAndHash(
        nextOpTime(), _nss, _uuid, doc, rid, computeDocValidationHash(doc));

    OtelMetricsCapturer capturer;
    ASSERT_OK(runOpSteadyState(op));

    assertMismatchCounters(capturer, {});
}

// shouldVerifyValidationHash returns true with steady-state secondary, feature enabled, supported
// collection, hash present.
TEST_F(VerifyValidationHashTest, TrueWhenAllConditionsMet) {
    EXPECT_TRUE(
        shouldVerify(_opCtx.get(), _nss, OplogApplication::Mode::kSecondary, CollectionHash{123}));
}

// shouldVerifyValidationHash returns false when the feature flag is disabled.
TEST_F(VerifyValidationHashTest, FalseWhenFeatureFlagDisabled) {
    unittest::ServerParameterGuard disableValidation(
        "featureFlagContinuousInternodeValidationPerDocument", false);
    EXPECT_FALSE(
        shouldVerify(_opCtx.get(), _nss, OplogApplication::Mode::kSecondary, CollectionHash{123}));
}

// shouldVerifyValidationHash returns false when the hash is absent.
TEST_F(VerifyValidationHashTest, FalseWhenHashAbsent) {
    EXPECT_FALSE(shouldVerify(_opCtx.get(), _nss, OplogApplication::Mode::kSecondary, boost::none));
}

// shouldVerifyValidationHash returns false for non-steady-state secondary modes.
TEST_F(VerifyValidationHashTest, FalseForNonSecondaryModes) {
    for (const auto mode : {OplogApplication::Mode::kInitialSync,
                            OplogApplication::Mode::kUnstableRecovering,
                            OplogApplication::Mode::kStableRecovering,
                            OplogApplication::Mode::kApplyOpsCmd}) {
        EXPECT_FALSE(shouldVerify(_opCtx.get(), _nss, mode, CollectionHash{123}))
            << OplogApplication::modeToString(mode);
    }
}

// shouldVerifyValidationHash returns false for an unsupported (non-recordIdsReplicated) collection.
TEST_F(VerifyValidationHashTest, FalseForUnsupportedCollection) {
    EXPECT_FALSE(shouldVerify(
        _opCtx.get(), _plainNss, OplogApplication::Mode::kSecondary, CollectionHash{123}));
}

TEST_F(VerifyValidationHashTest, PerCollectionEnabledByPerDocumentFeatureFlag) {
    unittest::ServerParameterGuard enablePerDocument(
        "featureFlagContinuousInternodeValidationPerDocument", true);

    EXPECT_TRUE(isContinuousInternodeValidationPerCollectionEnabled(_opCtx.get()));

    unittest::ServerParameterGuard disablePerDocument(
        "featureFlagContinuousInternodeValidationPerDocument", false);

    EXPECT_FALSE(isContinuousInternodeValidationPerCollectionEnabled(_opCtx.get()));
}

// Minimal stub provider for which continuous internode validation is part of the storage model.
class StubProviderRequiringContinuousInternodeValidation : public rss::StubPersistenceProvider {
public:
    std::string name() const override {
        return "StubProviderRequiringContinuousInternodeValidation";
    }
    bool shouldUseContinuousInternodeValidation() const override {
        return true;
    }
};

// The persistence provider enables validation on its own, so the FCV-gated feature flags are not
// consulted. Both the per-document and per-collection hashes are enabled together.
class ProviderDrivenValidationTest : public OplogApplierImplTest {
protected:
    void setUp() override {
        OplogApplierImplTest::setUp();
        rss::ReplicatedStorageService::get(_opCtx->getServiceContext())
            .setPersistenceProvider(
                std::make_unique<StubProviderRequiringContinuousInternodeValidation>());
    }

    unittest::ServerParameterGuard _perDocumentFlag{
        "featureFlagContinuousInternodeValidationPerDocument", false};
    unittest::ServerParameterGuard _perCollectionFlag{
        "featureFlagContinuousInternodeValidationPerCollection", false};
};

TEST_F(ProviderDrivenValidationTest, PerDocumentEnabledByProviderWithoutFeatureFlag) {
    EXPECT_TRUE(isContinuousInternodeValidationPerDocumentEnabled(_opCtx.get()));
}

TEST_F(ProviderDrivenValidationTest, PerCollectionEnabledByProviderWithoutFeatureFlag) {
    EXPECT_TRUE(isContinuousInternodeValidationPerCollectionEnabled(_opCtx.get()));
}

// The override only skips verification, so hashes are still emitted and accumulated even when the
// provider mandates validation.
TEST_F(ProviderDrivenValidationTest, OverrideKeepsHashEmissionMandatedByProvider) {
    unittest::ServerParameterGuard disableValidation("disableContinuousInternodeValidation", true);

    EXPECT_TRUE(isContinuousInternodeValidationPerDocumentEnabled(_opCtx.get()));
    EXPECT_TRUE(isContinuousInternodeValidationPerCollectionEnabled(_opCtx.get()));
}

TEST_F(ProviderDrivenValidationTest, PerCollectionOverrideDisablesPerCollectionEntirely) {
    disableContinuousInternodeValidationPerCollection.store(true);
    ON_BLOCK_EXIT([] { disableContinuousInternodeValidationPerCollection.store(false); });

    EXPECT_TRUE(isContinuousInternodeValidationPerDocumentEnabled(_opCtx.get()));
    EXPECT_FALSE(isContinuousInternodeValidationPerCollectionEnabled(_opCtx.get()));
}

TEST_F(ProviderDrivenValidationTest, PerCollectionOverrideEnableAtRuntimeAllowed) {
    ServerParameter* param = ServerParameterSet::getNodeParameterSet()->get(
        "disableContinuousInternodeValidationPerCollection");
    ASSERT_FALSE(disableContinuousInternodeValidationPerCollection.load());

    ASSERT_OK(param->set(
        BSON("disableContinuousInternodeValidationPerCollection" << true).firstElement()));
    ON_BLOCK_EXIT([] { disableContinuousInternodeValidationPerCollection.store(false); });

    ASSERT_TRUE(disableContinuousInternodeValidationPerCollection.load());
}

TEST_F(ProviderDrivenValidationTest, PerCollectionOverrideDisableAtRuntimeRejected) {
    ServerParameter* param = ServerParameterSet::getNodeParameterSet()->get(
        "disableContinuousInternodeValidationPerCollection");
    ASSERT_FALSE(disableContinuousInternodeValidationPerCollection.load());

    ASSERT_OK(param->set(
        BSON("disableContinuousInternodeValidationPerCollection" << true).firstElement()));
    ON_BLOCK_EXIT([] { disableContinuousInternodeValidationPerCollection.store(false); });

    const Status status = param->set(
        BSON("disableContinuousInternodeValidationPerCollection" << false).firstElement());
    ASSERT_EQ(status.code(), ErrorCodes::BadValue);
    ASSERT_TRUE(disableContinuousInternodeValidationPerCollection.load());
}

// The feature flag enables validation on providers that do not mandate it. The fixture-installed
// provider for the rest of these tests leaves the decision to the flag.
TEST_F(VerifyValidationHashTest, PerDocumentEnabledByFeatureFlagWithoutProvider) {
    ASSERT_FALSE(rss::ReplicatedStorageService::get(_opCtx->getServiceContext())
                     .getPersistenceProvider()
                     .shouldUseContinuousInternodeValidation());
    EXPECT_TRUE(isContinuousInternodeValidationPerDocumentEnabled(_opCtx.get()));
}

// The mitigation this override exists for: a hash this node disagrees with would otherwise be
// fatal, since 'continuousInternodeValidationFatalOnMismatch' defaults to true and this fixture
// leaves it there. With validation disabled the entry applies, and nothing is reported.
TEST_F(VerifyValidationHashTest, OverrideSkipsVerificationOfMismatchedHash) {
    unittest::ServerParameterGuard disableValidation("disableContinuousInternodeValidation", true);

    const RecordId rid(1);
    const BSONObj doc = BSON("_id" << 1 << "x" << 100);
    const OplogEntry op = makeInsertOplogEntryWithRecordIdAndHash(
        nextOpTime(), _nss, _uuid, doc, rid, corrupt(computeDocValidationHash(doc)));

    unittest::LogCaptureGuard logs;
    ASSERT_OK(runOpSteadyState(op));
    logs.stop();

    assertDocumentIs(rid, doc);
    EXPECT_EQ(logs.countBSONContainingSubset(BSON("id" << kMismatchLogId)), 0);
}

// The runtime override takes effect the next time verification eligibility is evaluated.
TEST_F(VerifyValidationHashTest, OverrideTakesEffectAtRuntime) {
    // Restores whatever the override held on the way out, including the store() calls below.
    unittest::ServerParameterGuard restoreOverride("disableContinuousInternodeValidation", false);

    ASSERT_TRUE(
        shouldVerify(_opCtx.get(), _nss, OplogApplication::Mode::kSecondary, CollectionHash{123}));

    disableContinuousInternodeValidation.store(true);
    EXPECT_FALSE(
        shouldVerify(_opCtx.get(), _nss, OplogApplication::Mode::kSecondary, CollectionHash{123}));
    EXPECT_TRUE(isContinuousInternodeValidationPerDocumentEnabled(_opCtx.get()));

    disableContinuousInternodeValidation.store(false);
    EXPECT_TRUE(
        shouldVerify(_opCtx.get(), _nss, OplogApplication::Mode::kSecondary, CollectionHash{123}));
}

// Validation hashes travel on the oplog and are checked as it is applied, so they are meaningless
// outside a replica set.
TEST_F(VerifyValidationHashTest, DisabledWhenNotAReplicaSet) {
    ReplicationCoordinator::set(
        _opCtx->getServiceContext(),
        std::make_unique<ReplicationCoordinatorMock>(_opCtx->getServiceContext(), ReplSettings{}));

    EXPECT_FALSE(isContinuousInternodeValidationPerDocumentEnabled(_opCtx.get()));
    EXPECT_FALSE(isContinuousInternodeValidationPerCollectionEnabled(_opCtx.get()));
}

TEST_F(VerifyValidationHashTest, DisabledOnShardedCluster) {
    serverGlobalParams.clusterRole = {ClusterRole::ShardServer};
    ON_BLOCK_EXIT([] { serverGlobalParams.clusterRole = ClusterRole::None; });

    EXPECT_TRUE(isContinuousInternodeValidationPerDocumentEnabled(_opCtx.get()));
    EXPECT_FALSE(isContinuousInternodeValidationPerCollectionEnabled(_opCtx.get()));
}

bool isCollectionHashEligibleFor(OperationContext* opCtx, const NamespaceString& nss) {
    auto coll = acquireCollection(
        opCtx,
        CollectionAcquisitionRequest::fromOpCtx(opCtx, nss, AcquisitionPrerequisites::kRead),
        MODE_IS);
    return isCollectionHashEligible(coll.getCollectionPtr());
}

TEST_F(VerifyValidationHashTest, EligibleWithReplicatedRecordIds) {
    EXPECT_TRUE(isCollectionHashEligibleFor(_opCtx.get(), _nss));
}

// A collection clustered on _id derives its record ids from its documents.
TEST_F(VerifyValidationHashTest, EligibleWhenClusteredOnId) {
    EXPECT_TRUE(isCollectionHashEligibleFor(_opCtx.get(), _clusteredNss));
    EXPECT_TRUE(isCollectionHashEligibleFor(_opCtx.get(), _timeseriesNss));
}

TEST_F(VerifyValidationHashTest, IneligibleWithoutReplicatedRecordIds) {
    EXPECT_FALSE(isCollectionHashEligibleFor(_opCtx.get(), _plainNss));
}

// The oplog is tracked by the replicated fast count under this flag, but its record ids are not
// replicated.
TEST_F(VerifyValidationHashTest, IneligibleForTheOplog) {
    unittest::ServerParameterGuard trackOplog("featureFlagSizeBasedOplogTruncationForDisagg", true);
    ASSERT_TRUE(isReplicatedFastCountEligible(NamespaceString::kRsOplogNamespace));
    EXPECT_FALSE(isCollectionHashEligibleFor(_opCtx.get(), NamespaceString::kRsOplogNamespace));
}

TEST_F(VerifyValidationHashTest, IneligibleForPreImages) {
    CollectionOptions options;
    options.clusteredIndex = clustered_util::makeCanonicalClusteredInfoForLegacyFormat();
    createCollection(_opCtx.get(), NamespaceString::kChangeStreamPreImagesNamespace, options);
    EXPECT_FALSE(isCollectionHashEligibleFor(_opCtx.get(),
                                             NamespaceString::kChangeStreamPreImagesNamespace));
}

TEST_F(VerifyValidationHashTest, IneligibleForUnreplicatedCollections) {
    const auto localNss = NamespaceString::createNamespaceString_forTest("local.clustered");
    CollectionOptions options;
    options.clusteredIndex = clustered_util::makeDefaultClusteredIdIndex();
    createCollection(_opCtx.get(), localNss, options);
    EXPECT_FALSE(isCollectionHashEligibleFor(_opCtx.get(), localNss));
}

TEST_F(VerifyValidationHashTest, IneligibleForImplicitlyReplicatedCollections) {
    CollectionOptions options;
    options.clusteredIndex = clustered_util::makeDefaultClusteredIdIndex();
    createCollection(_opCtx.get(), NamespaceString::kConfigImagesNamespace, options);
    EXPECT_FALSE(
        isCollectionHashEligibleFor(_opCtx.get(), NamespaceString::kConfigImagesNamespace));
}

template <typename Base>
class FatalOnMismatchTest : public Base {
protected:
    unittest::ServerParameterGuard _fatalOnMismatch{"continuousInternodeValidationFatalOnMismatch",
                                                    true};
};

template <typename Base>
class LogOnlyMismatchTest : public Base {
protected:
    unittest::ServerParameterGuard _fatalOnMismatch{"continuousInternodeValidationFatalOnMismatch",
                                                    false};
};

using VerifyValidationHashDeathTest = FatalOnMismatchTest<VerifyValidationHashTest>;
using VerifyValidationHashLogOnlyTest = LogOnlyMismatchTest<VerifyValidationHashTest>;

DEATH_TEST_F(VerifyValidationHashDeathTest, MismatchedHashFasserts, "12851600") {
    const RecordId rid(1);
    const BSONObj doc = BSON("_id" << 1 << "x" << 100);
    const CollectionHash wrongHash = computeDocValidationHash(doc) ^ CollectionHash { 1 };

    OplogEntry op =
        makeInsertOplogEntryWithRecordIdAndHash(nextOpTime(), _nss, _uuid, doc, rid, wrongHash);
    std::ignore = runOpSteadyState(op);
}

TEST_F(VerifyValidationHashTest, FatalOnMismatchDefaultsToEnabled) {
    EXPECT_TRUE(continuousInternodeValidationFatalOnMismatch.load());
}

class DurableVerifyValidationHashTest : public VerifyValidationHashTest {
protected:
    Options makeServiceContextOptions() override {
        return VerifyValidationHashTest::makeServiceContextOptions()
            .engine("wiredTiger")
            .inMemory(false);
    }
};

using VerifyValidationHashStartupTest = FatalOnMismatchTest<VerifyValidationHashTest>;
using VerifyValidationHashDurableStartupTest = FatalOnMismatchTest<DurableVerifyValidationHashTest>;
using VerifyValidationHashDurableDeathTest = FatalOnMismatchTest<DurableVerifyValidationHashTest>;

// A mismatch that reproduces from the last checkpoint is hit again on every restart, so making it
// fatal during startup would be a crash loop the node can never start out of. Startup logs it and
// carries on instead, even though the fatal behaviour is enabled.
TEST_F(VerifyValidationHashStartupTest, MismatchDuringStartupOnlyLogs) {
    int64_t nextId = 1;
    for (const auto state : {MemberState::RS_STARTUP, MemberState::RS_STARTUP2}) {
        setMemberState(state);

        // Each iteration uses its own '_id' and record id so it applies to an untouched slot.
        const RecordId rid(nextId);
        const BSONObj doc = BSON("_id" << nextId << "x" << 100);
        ++nextId;
        const CollectionHash actualHash = computeDocValidationHash(doc);
        OplogEntry op = makeInsertOplogEntryWithRecordIdAndHash(
            nextOpTime(), _nss, _uuid, doc, rid, corrupt(actualHash));

        unittest::LogCaptureGuard logs;
        ASSERT_OK(runOpSteadyState(op));
        logs.stop();

        assertDocumentIs(rid, doc);
        // The same log a fatal mismatch emits.
        EXPECT_EQ(logs.countBSONContainingSubset(BSON(
                      "id" << kMismatchLogId << "attr"
                           << BSON("expectedHash" << corrupt(actualHash).toString() << "actualHash"
                                                  << actualHash.toString() << "opType" << "i"))),
                  1)
            << "memberState: " << MemberState(state).toString();
        // The decision to survive it is recorded on its own line.
        EXPECT_EQ(logs.countBSONContainingSubset(
                      BSON("id" << kContinuingStartupLogId << "attr"
                                << BSON("memberState" << MemberState(state).toString()))),
                  1)
            << "memberState: " << MemberState(state).toString();
    }
}

TEST_F(VerifyValidationHashDurableStartupTest,
       StableTimestampAdvanceDoesNotEndFirstStorageCheckpoint) {
    setMemberState(MemberState::RS_SECONDARY);

    const Timestamp wt1Ts = nextOpTime().getTimestamp();
    static_cast<ReplicationCoordinatorMock*>(ReplicationCoordinator::get(_opCtx.get()))
        ->setRecoveryTimestamp(wt1Ts);
    auto* storageEngine = _opCtx->getServiceContext()->getStorageEngine();
    storageEngine->setInitialDataTimestamp(wt1Ts);
    storageEngine->setStableTimestamp(wt1Ts, /*force=*/true);
    storageEngine->checkpoint();
    ASSERT_EQ(storageEngine->getLastStableRecoveryTimestamp(), wt1Ts);

    const BSONObj firstDoc = BSON("_id" << 1 << "x" << 100);
    OplogEntry firstOp = makeInsertOplogEntryWithRecordIdAndHash(
        nextOpTime(), _nss, _uuid, firstDoc, RecordId(1), computeDocValidationHash(firstDoc));
    ASSERT_OK(runOpSteadyState(firstOp));

    const Timestamp stableOnlyTs = nextOpTime().getTimestamp();
    storageEngine->setStableTimestamp(stableOnlyTs, /*force=*/true);
    ASSERT_EQ(storageEngine->getLastStableRecoveryTimestamp(), wt1Ts);

    const RecordId rid(2);
    const BSONObj doc = BSON("_id" << 2 << "x" << 200);
    const CollectionHash actualHash = computeDocValidationHash(doc);
    OplogEntry op = makeInsertOplogEntryWithRecordIdAndHash(
        nextOpTime(), _nss, _uuid, doc, rid, corrupt(actualHash));

    unittest::LogCaptureGuard logs;
    ASSERT_OK(runOpSteadyState(op));
    logs.stop();

    assertDocumentIs(rid, doc);
    EXPECT_EQ(logs.countBSONContainingSubset(
                  BSON("id" << kMismatchLogId << "attr"
                            << BSON("expectedHash" << corrupt(actualHash).toString() << "actualHash"
                                                   << actualHash.toString() << "opType" << "i"))),
              1);
    EXPECT_EQ(logs.countBSONContainingSubset(BSON("id" << kContinuingStartupLogId)), 1);
}

DEATH_TEST_F(VerifyValidationHashDurableDeathTest,
             MismatchAfterSecondStorageCheckpointFasserts,
             "12851600") {
    setMemberState(MemberState::RS_SECONDARY);

    auto* storageEngine = _opCtx->getServiceContext()->getStorageEngine();
    const Timestamp wt1Ts = nextOpTime().getTimestamp();
    static_cast<ReplicationCoordinatorMock*>(ReplicationCoordinator::get(_opCtx.get()))
        ->setRecoveryTimestamp(wt1Ts);
    storageEngine->setInitialDataTimestamp(wt1Ts);
    storageEngine->setStableTimestamp(wt1Ts, /*force=*/true);
    storageEngine->checkpoint();

    const Timestamp wt2Ts = nextOpTime().getTimestamp();
    storageEngine->setStableTimestamp(wt2Ts, /*force=*/true);
    storageEngine->checkpoint();
    ASSERT_GT(storageEngine->getLastStableRecoveryTimestamp().value(), wt1Ts);

    const BSONObj secondDoc = BSON("_id" << 2 << "x" << 200);
    OplogEntry secondOp =
        makeInsertOplogEntryWithRecordIdAndHash(nextOpTime(),
                                                _nss,
                                                _uuid,
                                                secondDoc,
                                                RecordId(2),
                                                corrupt(computeDocValidationHash(secondDoc)));
    std::ignore = runOpSteadyState(secondOp);
}

// The startup exemption only covers startup. Once the node reaches steady state the same mismatch
// is fatal again, and the shared mismatch log is emitted on the way out: the death pattern matches
// that log rather than the fassert, which 'MismatchedHashFasserts' already covers.
DEATH_TEST_F(VerifyValidationHashDeathTest, MismatchAfterStartupFasserts, "12882800") {
    setMemberState(MemberState::RS_SECONDARY);

    const RecordId rid(1);
    const BSONObj doc = BSON("_id" << 1 << "x" << 100);
    OplogEntry op = makeInsertOplogEntryWithRecordIdAndHash(
        nextOpTime(), _nss, _uuid, doc, rid, corrupt(computeDocValidationHash(doc)));
    std::ignore = runOpSteadyState(op);
}

// The outcome is chosen per entry from the member state at the time, not latched by the first
// mismatch. The same node survives a mismatch while it is starting up and then aborts on the next
// one once it has left startup, with each entry logged the way its own state calls for.
DEATH_TEST_F(VerifyValidationHashDeathTest,
             MemberStateChangeBetweenMismatchesIsHonoured,
             "12851600") {
    setMemberState(MemberState::RS_STARTUP2);

    const RecordId startupRid(1);
    const BSONObj startupDoc = BSON("_id" << 1 << "x" << 100);
    OplogEntry startupOp =
        makeInsertOplogEntryWithRecordIdAndHash(nextOpTime(),
                                                _nss,
                                                _uuid,
                                                startupDoc,
                                                startupRid,
                                                corrupt(computeDocValidationHash(startupDoc)));

    unittest::LogCaptureGuard logs;
    ASSERT_OK(runOpSteadyState(startupOp));
    logs.stop();

    // Survived, and said so.
    assertDocumentIs(startupRid, startupDoc);
    EXPECT_EQ(logs.countBSONContainingSubset(BSON("id" << kMismatchLogId)), 1);
    EXPECT_EQ(logs.countBSONContainingSubset(BSON("id" << kContinuingStartupLogId)), 1);

    setMemberState(MemberState::RS_SECONDARY);

    // The same kind of mismatch, on a node that is no longer starting up, is fatal.
    const RecordId steadyRid(2);
    const BSONObj steadyDoc = BSON("_id" << 2 << "x" << 200);
    OplogEntry steadyOp =
        makeInsertOplogEntryWithRecordIdAndHash(nextOpTime(),
                                                _nss,
                                                _uuid,
                                                steadyDoc,
                                                steadyRid,
                                                corrupt(computeDocValidationHash(steadyDoc)));
    std::ignore = runOpSteadyState(steadyOp);
}

// With the fatal behaviour disabled, startup reports the mismatch itself exactly once, the same way
// every other state does. The startup exemption only adds the separate line recording that startup
// continued, it does not report the mismatch a second time.
TEST_F(VerifyValidationHashLogOnlyTest, StartupMismatchWithFatalDisabledLogsOnce) {
    setMemberState(MemberState::RS_STARTUP2);

    const RecordId rid(1);
    const BSONObj doc = BSON("_id" << 1 << "x" << 100);
    OplogEntry op = makeInsertOplogEntryWithRecordIdAndHash(
        nextOpTime(), _nss, _uuid, doc, rid, corrupt(computeDocValidationHash(doc)));

    assertOnlyLogsMismatches([&] { return runOpSteadyState(op); }, {insertMismatch(doc)});

    assertDocumentIs(rid, doc);
}

// With 'continuousInternodeValidationFatalOnMismatch' disabled the mismatch is only logged, and
// oplog application proceeds.
TEST_F(VerifyValidationHashLogOnlyTest, InsertMismatchedHashOnlyLogs) {
    const RecordId rid(1);
    const BSONObj doc = BSON("_id" << 1 << "x" << 100);

    OplogEntry op = makeInsertOplogEntryWithRecordIdAndHash(
        nextOpTime(), _nss, _uuid, doc, rid, corrupt(computeDocValidationHash(doc)));

    assertOnlyLogsMismatches([&] { return runOpSteadyState(op); }, {insertMismatch(doc)});

    assertDocumentIs(rid, doc);
}

// A mismatch on a delete is logged and the document is still removed.
TEST_F(VerifyValidationHashLogOnlyTest, DeleteMismatchedHashOnlyLogs) {
    const RecordId rid(1);
    const BSONObj doc = BSON("_id" << 1 << "x" << 100);
    insertDocumentAtRecordId(_opCtx.get(), _nss, doc, rid);

    OplogEntry op = makeDeleteOplogEntryWithRecordIdAndHash(
        nextOpTime(), _nss, _uuid, BSON("_id" << 1), rid, corrupt(computeDocValidationHash(doc)));

    assertOnlyLogsMismatches([&] { return runOpSteadyState(op); }, {deleteMismatch(doc)});

    assertNoDocumentAt(rid);
}

// Each op type bumps only its own mismatch counter.
TEST_F(VerifyValidationHashLogOnlyTest, InsertMismatchIncrementsOnlyInsertCounter) {
    const RecordId rid(1);
    const BSONObj doc = BSON("_id" << 1 << "x" << 100);

    OplogEntry op = makeInsertOplogEntryWithRecordIdAndHash(
        nextOpTime(), _nss, _uuid, doc, rid, corrupt(computeDocValidationHash(doc)));

    OtelMetricsCapturer capturer;
    if (!OtelMetricsCapturer::canReadMetrics()) {
        return;
    }
    ASSERT_OK(runOpSteadyState(op));

    EXPECT_EQ(readMismatchCounter(capturer, OpTypeEnum::kInsert), 1);
    EXPECT_EQ(readMismatchCounter(capturer, OpTypeEnum::kUpdate), 0);
    EXPECT_EQ(readMismatchCounter(capturer, OpTypeEnum::kDelete), 0);
}

TEST_F(VerifyValidationHashLogOnlyTest, UpdateMismatchIncrementsOnlyUpdateCounter) {
    const RecordId rid(1);
    const BSONObj preImage = BSON("_id" << 1 << "x" << 100);
    insertDocumentAtRecordId(_opCtx.get(), _nss, preImage, rid);

    const BSONObj postImage = BSON("_id" << 1 << "x" << 200);
    OplogEntry op = makeUpdateOplogEntryWithRecordIdAndHash(
        nextOpTime(),
        _nss,
        BSON("_id" << 1),
        postImage,
        rid,
        corrupt(computeUpdateValidationHash(preImage, postImage)));

    OtelMetricsCapturer capturer;
    if (!OtelMetricsCapturer::canReadMetrics()) {
        return;
    }
    ASSERT_OK(runOpSteadyState(op));

    EXPECT_EQ(readMismatchCounter(capturer, OpTypeEnum::kUpdate), 1);
    EXPECT_EQ(readMismatchCounter(capturer, OpTypeEnum::kInsert), 0);
    EXPECT_EQ(readMismatchCounter(capturer, OpTypeEnum::kDelete), 0);
}

TEST_F(VerifyValidationHashLogOnlyTest, DeleteMismatchIncrementsOnlyDeleteCounter) {
    const RecordId rid(1);
    const BSONObj doc = BSON("_id" << 1 << "x" << 100);
    insertDocumentAtRecordId(_opCtx.get(), _nss, doc, rid);

    OplogEntry op = makeDeleteOplogEntryWithRecordIdAndHash(
        nextOpTime(), _nss, _uuid, BSON("_id" << 1), rid, corrupt(computeDocValidationHash(doc)));

    OtelMetricsCapturer capturer;
    if (!OtelMetricsCapturer::canReadMetrics()) {
        return;
    }
    ASSERT_OK(runOpSteadyState(op));

    EXPECT_EQ(readMismatchCounter(capturer, OpTypeEnum::kDelete), 1);
    EXPECT_EQ(readMismatchCounter(capturer, OpTypeEnum::kInsert), 0);
    EXPECT_EQ(readMismatchCounter(capturer, OpTypeEnum::kUpdate), 0);
}

// Repeated mismatches on the same op type accumulate.
TEST_F(VerifyValidationHashLogOnlyTest, RepeatedInsertMismatchesAccumulate) {
    OtelMetricsCapturer capturer;
    if (!OtelMetricsCapturer::canReadMetrics()) {
        return;
    }

    for (int i = 1; i <= 3; ++i) {
        const RecordId rid(i);
        const BSONObj doc = BSON("_id" << i << "x" << 100);
        OplogEntry op = makeInsertOplogEntryWithRecordIdAndHash(
            nextOpTime(), _nss, _uuid, doc, rid, corrupt(computeDocValidationHash(doc)));
        ASSERT_OK(runOpSteadyState(op));

        EXPECT_EQ(readMismatchCounter(capturer, OpTypeEnum::kInsert), i);
        EXPECT_EQ(readMismatchCounter(capturer, OpTypeEnum::kUpdate), 0);
        EXPECT_EQ(readMismatchCounter(capturer, OpTypeEnum::kDelete), 0);
    }
}

TEST_F(VerifyValidationHashTest, InsertWithNestedArraysMatchingHashAppliesCleanly) {
    const RecordId rid(1);
    const BSONObj doc =
        BSON("_id" << 1 << "tags" << BSON_ARRAY("a" << "b") << "items"
                   << BSON_ARRAY(BSON("sku" << 1 << "qty" << 5)
                                 << BSON("sku" << 2 << "qty" << BSON_ARRAY(1 << 2))));
    const CollectionHash hash = computeDocValidationHash(doc);

    OplogEntry op =
        makeInsertOplogEntryWithRecordIdAndHash(nextOpTime(), _nss, _uuid, doc, rid, hash);
    ASSERT_OK(runOpSteadyState(op));

    ASSERT_TRUE(documentExistsAtRecordId(_opCtx.get(), _nss, rid));
    ASSERT_BSONOBJ_EQ(doc, *documentAtRecordId(_opCtx.get(), _nss, rid));
}

TEST_F(VerifyValidationHashTest, GroupedInsertsMatchingHashAppliesCleanly) {
    const RecordId rid1(1);
    const RecordId rid2(2);
    const BSONObj doc1 = BSON("_id" << 1 << "x" << 100);
    const BSONObj doc2 = BSON("_id" << 2 << "x" << 200);

    OplogEntry op1 = makeInsertOplogEntryWithRecordIdAndHash(
        nextOpTime(), _nss, _uuid, doc1, rid1, computeDocValidationHash(doc1));
    OplogEntry op2 = makeInsertOplogEntryWithRecordIdAndHash(
        nextOpTime(), _nss, _uuid, doc2, rid2, computeDocValidationHash(doc2));
    std::vector<ApplierOperation> ops = {ApplierOperation{&op1}, ApplierOperation{&op2}};
    ASSERT_OK(applyGroupedInsertsSteadyState(ops));

    ASSERT_TRUE(documentExistsAtRecordId(_opCtx.get(), _nss, rid1));
    ASSERT_BSONOBJ_EQ(doc1, *documentAtRecordId(_opCtx.get(), _nss, rid1));
    ASSERT_TRUE(documentExistsAtRecordId(_opCtx.get(), _nss, rid2));
    ASSERT_BSONOBJ_EQ(doc2, *documentAtRecordId(_opCtx.get(), _nss, rid2));
}

DEATH_TEST_F(VerifyValidationHashDeathTest,
             GroupedInsertsMismatchOnSecondEntryFasserts,
             "12851600") {
    const RecordId rid1(1);
    const RecordId rid2(2);
    const BSONObj doc1 = BSON("_id" << 1 << "x" << 100);
    const BSONObj doc2 = BSON("_id" << 2 << "x" << 200);

    OplogEntry op1 = makeInsertOplogEntryWithRecordIdAndHash(
        nextOpTime(), _nss, _uuid, doc1, rid1, computeDocValidationHash(doc1));
    OplogEntry op2 = makeInsertOplogEntryWithRecordIdAndHash(
        nextOpTime(), _nss, _uuid, doc2, rid2, computeDocValidationHash(doc2) ^ CollectionHash{1});
    std::vector<ApplierOperation> ops = {ApplierOperation{&op1}, ApplierOperation{&op2}};

    std::ignore = applyGroupedInsertsSteadyState(ops);
}

// Every mismatch in a grouped insert is reported, not just the first one, and the batch still
// commits.
TEST_F(VerifyValidationHashLogOnlyTest, GroupedInsertsMismatchOnEveryEntryOnlyLogs) {
    const RecordId rid1(1);
    const RecordId rid2(2);
    const BSONObj doc1 = BSON("_id" << 1 << "x" << 100);
    const BSONObj doc2 = BSON("_id" << 2 << "x" << 200);

    OplogEntry op1 = makeInsertOplogEntryWithRecordIdAndHash(
        nextOpTime(), _nss, _uuid, doc1, rid1, corrupt(computeDocValidationHash(doc1)));
    OplogEntry op2 = makeInsertOplogEntryWithRecordIdAndHash(
        nextOpTime(), _nss, _uuid, doc2, rid2, corrupt(computeDocValidationHash(doc2)));
    std::vector<ApplierOperation> ops = {ApplierOperation{&op1}, ApplierOperation{&op2}};

    assertOnlyLogsMismatches([&] { return applyGroupedInsertsSteadyState(ops); },
                             {insertMismatch(doc1), insertMismatch(doc2)});

    assertDocumentIs(rid1, doc1);
    assertDocumentIs(rid2, doc2);
}

TEST_F(VerifyValidationHashTest, DeleteMatchingHashAppliesCleanly) {
    const RecordId rid(1);
    const BSONObj doc = BSON("_id" << 1 << "x" << 100);
    insertDocumentAtRecordId(_opCtx.get(), _nss, doc, rid);

    const CollectionHash hash = computeDocValidationHash(doc);
    OplogEntry op = makeDeleteOplogEntryWithRecordIdAndHash(
        nextOpTime(), _nss, _uuid, BSON("_id" << 1), rid, hash);
    ASSERT_OK(runOpSteadyState(op));

    EXPECT_FALSE(documentExistsAtRecordId(_opCtx.get(), _nss, rid));
}

DEATH_TEST_F(VerifyValidationHashDeathTest, DeleteMismatchedHashFasserts, "12851600") {
    const RecordId rid(1);
    const BSONObj doc = BSON("_id" << 1 << "x" << 100);
    insertDocumentAtRecordId(_opCtx.get(), _nss, doc, rid);

    const CollectionHash wrongHash = computeDocValidationHash(doc) ^ CollectionHash { 1 };
    OplogEntry op = makeDeleteOplogEntryWithRecordIdAndHash(
        nextOpTime(), _nss, _uuid, BSON("_id" << 1), rid, wrongHash);
    std::ignore = runOpSteadyState(op);
}

// Builds the $v:2 delta update that the primary would have logged for the given pre-image ->
// post-image transition.
BSONObj makeDelta(const BSONObj& preImage, const BSONObj& postImage) {
    return update_oplog_entry::makeDeltaOplogEntry(
        doc_diff::computeOplogDiff_forTest(preImage, postImage));
}

TEST_F(VerifyValidationHashTest, UpdateMatchingHashAppliesCleanly) {
    const RecordId rid(1);
    const BSONObj preImage = BSON("_id" << 1 << "x" << 100);
    insertDocumentAtRecordId(_opCtx.get(), _nss, preImage, rid);

    const BSONObj query = BSON("_id" << 1);
    const BSONObj postImage = BSON("_id" << 1 << "x" << 200);
    const CollectionHash hash = computeUpdateValidationHash(preImage, postImage);

    OplogEntry op =
        makeUpdateOplogEntryWithRecordIdAndHash(nextOpTime(), _nss, query, postImage, rid, hash);
    ASSERT_OK(runOpSteadyState(op));

    ASSERT_TRUE(documentExistsAtRecordId(_opCtx.get(), _nss, rid));
    ASSERT_BSONOBJ_EQ(postImage, *documentAtRecordId(_opCtx.get(), _nss, rid));
}

// The update hash covers both images, so two updates that converge on the same post-image from
// different pre-images should hash differently.
TEST_F(VerifyValidationHashTest, UpdateHashDependsOnPreImage) {
    const BSONObj postImage = BSON("_id" << 1 << "x" << 200);
    const BSONObj preImage1 = BSON("_id" << 1 << "x" << 100);
    const BSONObj preImage2 = BSON("_id" << 1 << "x" << 150);

    EXPECT_NE(computeUpdateValidationHash(preImage1, postImage),
              computeUpdateValidationHash(preImage2, postImage));
    EXPECT_NE(computeUpdateValidationHash(preImage1, postImage),
              computeDocValidationHash(postImage));
}

DEATH_TEST_F(VerifyValidationHashDeathTest, UpdateMismatchedHashFasserts, "12851600") {
    const RecordId rid(1);
    const BSONObj preImage = BSON("_id" << 1 << "x" << 100);
    insertDocumentAtRecordId(_opCtx.get(), _nss, preImage, rid);

    const BSONObj query = BSON("_id" << 1);
    const BSONObj postImage = BSON("_id" << 1 << "x" << 200);
    const CollectionHash wrongHash =
        computeUpdateValidationHash(preImage, postImage) ^ CollectionHash { 1 };

    OplogEntry op = makeUpdateOplogEntryWithRecordIdAndHash(
        nextOpTime(), _nss, query, postImage, rid, wrongHash);
    std::ignore = runOpSteadyState(op);
}

// A mismatch on an update is logged, and the post-image is still applied. The logged field-level
// diff is taken between the pre-image and what this node stored.
TEST_F(VerifyValidationHashLogOnlyTest, UpdateMismatchedHashOnlyLogs) {
    const RecordId rid(1);
    const BSONObj preImage = BSON("_id" << 1 << "x" << 100);
    insertDocumentAtRecordId(_opCtx.get(), _nss, preImage, rid);

    const BSONObj postImage = BSON("_id" << 1 << "x" << 200);
    OplogEntry op = makeUpdateOplogEntryWithRecordIdAndHash(
        nextOpTime(),
        _nss,
        BSON("_id" << 1),
        postImage,
        rid,
        corrupt(computeUpdateValidationHash(preImage, postImage)));

    assertOnlyLogsMismatches([&] { return runOpSteadyState(op); },
                             {updateMismatch(preImage, postImage)});

    assertDocumentIs(rid, postImage);
}

// The log-only counterpart of 'UpdateWithDeltaDivergentPreImageFasserts'. The divergence is only
// visible through the hash, so the node records it and then converges on the primary's post-image,
// leaving no trace of the divergence on disk.
TEST_F(VerifyValidationHashLogOnlyTest, UpdateWithDeltaDivergentPreImageOnlyLogs) {
    const RecordId rid(1);
    const BSONObj localPreImage = BSON("_id" << 1 << "x" << 100);
    insertDocumentAtRecordId(_opCtx.get(), _nss, localPreImage, rid);

    const BSONObj primaryPreImage = BSON("_id" << 1 << "x" << 150);
    const BSONObj sharedPostImage = BSON("_id" << 1 << "x" << 200);
    const CollectionHash primaryHash =
        computeUpdateValidationHash(primaryPreImage, sharedPostImage);

    OplogEntry op =
        makeUpdateOplogEntryWithRecordIdAndHash(nextOpTime(),
                                                _nss,
                                                BSON("_id" << 1),
                                                makeDelta(primaryPreImage, sharedPostImage),
                                                rid,
                                                primaryHash);

    // The primary's hash is not this node's hash with a bit flipped, so the expectation cannot come
    // from updateMismatch(). The two nodes agree on the post-image and disagree only on the
    // pre-image, so the logged post-image hash is the one the primary folded into 'primaryHash'
    // while the logged pre-image hash is not, which is what tells the two cases apart.
    assertOnlyLogsMismatches(
        [&] { return runOpSteadyState(op); },
        {{.expectedHash = primaryHash,
          .actualHash = computeUpdateValidationHash(localPreImage, sharedPostImage),
          .opType = "u",
          .fieldLevelDiff = doc_diff::computeInlineDiff(localPreImage, sharedPostImage)->toString(),
          .preImage = localPreImage.toString(),
          .postImage = sharedPostImage.toString(),
          .preImageHash = computeDocValidationHash(localPreImage),
          .postImageHash = computeDocValidationHash(sharedPostImage)}});

    // The primary's hash is this node's post-image hash XOR-ed with the primary's own pre-image
    // hash, so the logged components isolate the divergence to the pre-image.
    EXPECT_EQ(primaryHash ^ computeDocValidationHash(sharedPostImage),
              computeDocValidationHash(primaryPreImage));
    EXPECT_NE(computeDocValidationHash(localPreImage), computeDocValidationHash(primaryPreImage));

    assertDocumentIs(rid, sharedPostImage);
}

TEST_F(VerifyValidationHashTest, UpdateWrongHashInInitialSyncModeIsIgnored) {
    const RecordId rid(1);
    const BSONObj preImage = BSON("_id" << 1 << "x" << 100);
    insertDocumentAtRecordId(_opCtx.get(), _nss, preImage, rid);

    const BSONObj postImage = BSON("_id" << 1 << "x" << 200);
    const CollectionHash wrongHash =
        computeUpdateValidationHash(preImage, postImage) ^ CollectionHash { 1 };

    OplogEntry op = makeUpdateOplogEntryWithRecordIdAndHash(
        nextOpTime(), _nss, BSON("_id" << 1), postImage, rid, wrongHash);
    ASSERT_OK(runOpInitialSync(op));

    ASSERT_TRUE(documentExistsAtRecordId(_opCtx.get(), _nss, rid));
    ASSERT_BSONOBJ_EQ(postImage, *documentAtRecordId(_opCtx.get(), _nss, rid));
}

// A $v:2 delta update, where the secondary derives the post-image itself, applies cleanly. Both
// images are the same size, so the update is applied through the in-place path with
// updateDocumentWithDamages().
TEST_F(VerifyValidationHashTest, UpdateWithDeltaMatchingHashAppliesCleanly) {
    const RecordId rid(1);
    const BSONObj preImage = BSON("_id" << 1 << "x" << 100 << "y" << 7);
    insertDocumentAtRecordId(_opCtx.get(), _nss, preImage, rid);

    const BSONObj query = BSON("_id" << 1);
    const BSONObj expectedPostImage = BSON("_id" << 1 << "x" << 200 << "y" << 7);
    const CollectionHash hash = computeUpdateValidationHash(preImage, expectedPostImage);

    OplogEntry op = makeUpdateOplogEntryWithRecordIdAndHash(
        nextOpTime(), _nss, query, makeDelta(preImage, expectedPostImage), rid, hash);
    ASSERT_OK(runOpSteadyState(op));

    ASSERT_TRUE(documentExistsAtRecordId(_opCtx.get(), _nss, rid));
    ASSERT_BSONOBJ_EQ(expectedPostImage, *documentAtRecordId(_opCtx.get(), _nss, rid));
}

// This test exercises the non-in-place path for updates. We check that a delta whose insert section
// adds a new field is verified correctly.
TEST_F(VerifyValidationHashTest, UpdateAddingFieldWithDeltaMatchingHashAppliesCleanly) {
    const RecordId rid(1);
    const BSONObj preImage = BSON("_id" << 1 << "x" << 100);
    insertDocumentAtRecordId(_opCtx.get(), _nss, preImage, rid);

    const BSONObj expectedPostImage = BSON("_id" << 1 << "x" << 100 << "added" << "new field");
    const CollectionHash hash = computeUpdateValidationHash(preImage, expectedPostImage);

    OplogEntry op = makeUpdateOplogEntryWithRecordIdAndHash(
        nextOpTime(), _nss, BSON("_id" << 1), makeDelta(preImage, expectedPostImage), rid, hash);
    ASSERT_OK(runOpSteadyState(op));

    ASSERT_TRUE(documentExistsAtRecordId(_opCtx.get(), _nss, rid));
    ASSERT_BSONOBJ_EQ(expectedPostImage, *documentAtRecordId(_opCtx.get(), _nss, rid));
}

// This test exercises the non-in-place path for updates. We check that a delta whose delete
// section removes a field is verified correctly.
TEST_F(VerifyValidationHashTest, UpdateRemovingFieldWithDeltaMatchingHashAppliesCleanly) {
    const RecordId rid(1);
    const BSONObj preImage = BSON("_id" << 1 << "x" << 100 << "removed" << "field");
    insertDocumentAtRecordId(_opCtx.get(), _nss, preImage, rid);

    const BSONObj expectedPostImage = BSON("_id" << 1 << "x" << 100);
    const CollectionHash hash = computeUpdateValidationHash(preImage, expectedPostImage);

    OplogEntry op = makeUpdateOplogEntryWithRecordIdAndHash(
        nextOpTime(), _nss, BSON("_id" << 1), makeDelta(preImage, expectedPostImage), rid, hash);
    ASSERT_OK(runOpSteadyState(op));

    ASSERT_TRUE(documentExistsAtRecordId(_opCtx.get(), _nss, rid));
    ASSERT_BSONOBJ_EQ(expectedPostImage, *documentAtRecordId(_opCtx.get(), _nss, rid));
}

// The divergence check on the non-in-place path. The two nodes' pre-images differ only in the field
// the delta overwrites, and the delta changes the document's size, so this converges on a shared
// post-image via updateDocument() rather than updateDocumentWithDamages().
DEATH_TEST_F(VerifyValidationHashDeathTest,
             UpdateGrowingDocumentDivergentPreImageFasserts,
             "12851600") {
    const RecordId rid(1);
    const BSONObj localPreImage = BSON("_id" << 1 << "x" << 100);
    insertDocumentAtRecordId(_opCtx.get(), _nss, localPreImage, rid);

    const BSONObj primaryPreImage = BSON("_id" << 1 << "x" << 150);
    const BSONObj sharedPostImage = BSON("_id" << 1 << "x" << "grown into a string");
    ASSERT_GT(sharedPostImage.objsize(), localPreImage.objsize());
    const CollectionHash primaryHash =
        computeUpdateValidationHash(primaryPreImage, sharedPostImage);

    OplogEntry op =
        makeUpdateOplogEntryWithRecordIdAndHash(nextOpTime(),
                                                _nss,
                                                BSON("_id" << 1),
                                                makeDelta(primaryPreImage, sharedPostImage),
                                                rid,
                                                primaryHash);
    std::ignore = runOpSteadyState(op);
}

// This node's pre-image diverges from the primary's, but applying the delta yields the same
// post-image. The pre-image's contribution to the hash is the only thing that catches the
// divergence.
DEATH_TEST_F(VerifyValidationHashDeathTest, UpdateWithDeltaDivergentPreImageFasserts, "12851600") {
    const RecordId rid(1);
    // What this node has.
    const BSONObj localPreImage = BSON("_id" << 1 << "x" << 100);
    insertDocumentAtRecordId(_opCtx.get(), _nss, localPreImage, rid);

    // What the primary had when it computed the hash. Setting x to 200 from either pre-image yields
    // the same post-image.
    const BSONObj primaryPreImage = BSON("_id" << 1 << "x" << 150);
    const BSONObj sharedPostImage = BSON("_id" << 1 << "x" << 200);

    const BSONObj query = BSON("_id" << 1);
    const CollectionHash primaryHash =
        computeUpdateValidationHash(primaryPreImage, sharedPostImage);

    OplogEntry op = makeUpdateOplogEntryWithRecordIdAndHash(
        nextOpTime(), _nss, query, makeDelta(primaryPreImage, sharedPostImage), rid, primaryHash);
    std::ignore = runOpSteadyState(op);
}

// An update whose images contain arrays and nested subdocuments applies cleanly.
TEST_F(VerifyValidationHashTest, UpdateWithNestedArraysMatchingHashAppliesCleanly) {
    const RecordId rid(1);
    const BSONObj preImage =
        BSON("_id" << 1 << "tags" << BSON_ARRAY("a" << "b") << "items"
                   << BSON_ARRAY(BSON("sku" << 1 << "qty" << 5)
                                 << BSON("sku" << 2 << "qty" << BSON_ARRAY(1 << 2))));
    insertDocumentAtRecordId(_opCtx.get(), _nss, preImage, rid);

    const BSONObj postImage =
        BSON("_id" << 1 << "tags" << BSON_ARRAY("a" << "b" << "c") << "items"
                   << BSON_ARRAY(BSON("sku" << 1 << "qty" << 6)
                                 << BSON("sku" << 2 << "qty" << BSON_ARRAY(1 << 2 << 3))));
    const CollectionHash hash = computeUpdateValidationHash(preImage, postImage);

    OplogEntry op = makeUpdateOplogEntryWithRecordIdAndHash(
        nextOpTime(), _nss, BSON("_id" << 1), postImage, rid, hash);
    ASSERT_OK(runOpSteadyState(op));

    ASSERT_TRUE(documentExistsAtRecordId(_opCtx.get(), _nss, rid));
    ASSERT_BSONOBJ_EQ(postImage, *documentAtRecordId(_opCtx.get(), _nss, rid));
}

// A $v:2 delta that rewrites one element of an array in-place.
TEST_F(VerifyValidationHashTest, UpdateWithArrayElementDeltaMatchingHashAppliesCleanly) {
    const RecordId rid(1);
    const BSONObj preImage = BSON("_id" << 1 << "arr" << BSON_ARRAY(10 << 20 << 30));
    insertDocumentAtRecordId(_opCtx.get(), _nss, preImage, rid);

    const BSONObj expectedPostImage = BSON("_id" << 1 << "arr" << BSON_ARRAY(10 << 99 << 30));
    const CollectionHash hash = computeUpdateValidationHash(preImage, expectedPostImage);

    // Rewrites arr[1].
    OplogEntry op = makeUpdateOplogEntryWithRecordIdAndHash(
        nextOpTime(), _nss, BSON("_id" << 1), makeDelta(preImage, expectedPostImage), rid, hash);
    ASSERT_OK(runOpSteadyState(op));

    ASSERT_TRUE(documentExistsAtRecordId(_opCtx.get(), _nss, rid));
    ASSERT_BSONOBJ_EQ(expectedPostImage, *documentAtRecordId(_opCtx.get(), _nss, rid));
}

// A $v:2 delta that grows an array, which changes the document size and so cannot be applied
// in-place.
TEST_F(VerifyValidationHashTest, UpdateGrowingArrayWithDeltaMatchingHashAppliesCleanly) {
    const RecordId rid(1);
    const BSONObj preImage = BSON("_id" << 1 << "arr" << BSON_ARRAY(10 << 20));
    insertDocumentAtRecordId(_opCtx.get(), _nss, preImage, rid);

    const BSONObj expectedPostImage =
        BSON("_id" << 1 << "arr" << BSON_ARRAY(10 << 20 << "appended"));
    const CollectionHash hash = computeUpdateValidationHash(preImage, expectedPostImage);

    // Appends a third element.
    OplogEntry op = makeUpdateOplogEntryWithRecordIdAndHash(
        nextOpTime(), _nss, BSON("_id" << 1), makeDelta(preImage, expectedPostImage), rid, hash);
    ASSERT_OK(runOpSteadyState(op));

    ASSERT_TRUE(documentExistsAtRecordId(_opCtx.get(), _nss, rid));
    ASSERT_BSONOBJ_EQ(expectedPostImage, *documentAtRecordId(_opCtx.get(), _nss, rid));
}

// A clustered collection carries no replicated record ids, but its record ids are derived from its
// documents, so the hash on its entries is still verified.
TEST_F(VerifyValidationHashTest, TrueForClusteredCollection) {
    const BSONObj doc = BSON("_id" << 1);
    const OplogEntry op =
        withValidationHash(makeInsertDocumentOplogEntry(nextOpTime(), _clusteredNss, doc),
                           computeDocValidationHash(doc));

    auto coll = acquireCollection(_opCtx.get(),
                                  CollectionAcquisitionRequest::fromOpCtx(
                                      _opCtx.get(), _clusteredNss, AcquisitionPrerequisites::kRead),
                                  MODE_IS);
    // Otherwise this would be passing on the replicated record id predicate instead.
    ASSERT_FALSE(coll.getCollectionPtr()->areRecordIdsReplicated());

    EXPECT_TRUE(
        shouldVerifyFor(_opCtx.get(), _clusteredNss, OplogApplication::Mode::kSecondary, op));
}

TEST_F(VerifyValidationHashTest, ClusteredInsertMatchingHashAppliesCleanly) {
    const BSONObj doc = BSON("_id" << 1 << "x" << 100);
    const OplogEntry op =
        withValidationHash(makeInsertDocumentOplogEntry(nextOpTime(), _clusteredNss, doc),
                           computeDocValidationHash(doc));
    ASSERT_OK(runOpSteadyState(op));

    assertClusteredDocumentIs(BSON("_id" << 1), doc);
}

DEATH_TEST_F(VerifyValidationHashDeathTest, ClusteredInsertMismatchedHashFasserts, "12851600") {
    const BSONObj doc = BSON("_id" << 1 << "x" << 100);
    const OplogEntry op =
        withValidationHash(makeInsertDocumentOplogEntry(nextOpTime(), _clusteredNss, doc),
                           corrupt(computeDocValidationHash(doc)));
    std::ignore = runOpSteadyState(op);
}

// The insert appliers have no record id to hand the mismatch diagnostics for a clustered
// collection, so it is derived from the document. The empty field-level diff is what proves the
// derivation found the document this node stored: without it there would be nothing to diff
// against and the diff would report the whole document as missing.
TEST_F(VerifyValidationHashLogOnlyTest, ClusteredInsertMismatchedHashOnlyLogs) {
    const BSONObj doc = BSON("_id" << 1 << "x" << 100);
    const OplogEntry op =
        withValidationHash(makeInsertDocumentOplogEntry(nextOpTime(), _clusteredNss, doc),
                           corrupt(computeDocValidationHash(doc)));

    assertOnlyLogsMismatches([&] { return runOpSteadyState(op); }, {insertMismatch(doc)});

    assertClusteredDocumentIs(BSON("_id" << 1), doc);
}

// The grouped inserts path decides the collection is supported once for the whole batch.
TEST_F(VerifyValidationHashLogOnlyTest, ClusteredGroupedInsertsMismatchOnEveryEntryOnlyLogs) {
    const BSONObj doc1 = BSON("_id" << 1 << "x" << 100);
    const BSONObj doc2 = BSON("_id" << 2 << "x" << 200);

    OplogEntry op1 =
        withValidationHash(makeInsertDocumentOplogEntry(nextOpTime(), _clusteredNss, doc1),
                           corrupt(computeDocValidationHash(doc1)));
    OplogEntry op2 =
        withValidationHash(makeInsertDocumentOplogEntry(nextOpTime(), _clusteredNss, doc2),
                           corrupt(computeDocValidationHash(doc2)));
    std::vector<ApplierOperation> ops = {ApplierOperation{&op1}, ApplierOperation{&op2}};

    assertOnlyLogsMismatches([&] { return applyGroupedInsertsSteadyState(ops); },
                             {insertMismatch(doc1), insertMismatch(doc2)});

    assertClusteredDocumentIs(BSON("_id" << 1), doc1);
    assertClusteredDocumentIs(BSON("_id" << 2), doc2);
}

// Updates and deletes on a clustered collection reach the hash check only through the by-record-id
// apply fast path, which derives the record id from the entry's _id. Without it they are routed
// through the query system, which has no hash check. Inserts do not depend on the fast path.
class ClusteredFastPathValidationHashTest : public VerifyValidationHashTest {
protected:
    unittest::ServerParameterGuard _clusteredFastPathFlag{
        "featureFlagClusteredCollectionOplogApplyFastPath", true};
};
using ClusteredFastPathValidationHashDeathTest =
    FatalOnMismatchTest<ClusteredFastPathValidationHashTest>;

TEST_F(ClusteredFastPathValidationHashTest, ClusteredUpdateMatchingHashAppliesCleanly) {
    const BSONObj preImage = BSON("_id" << 1 << "x" << 100);
    insertClusteredDocument(preImage);

    const BSONObj postImage = BSON("_id" << 1 << "x" << 200);
    const OplogEntry op = withValidationHash(
        makeUpdateDocumentOplogEntry(nextOpTime(), _clusteredNss, BSON("_id" << 1), postImage),
        computeUpdateValidationHash(preImage, postImage));
    ASSERT_OK(runOpSteadyState(op));

    assertClusteredDocumentIs(BSON("_id" << 1), postImage);
}

DEATH_TEST_F(ClusteredFastPathValidationHashDeathTest,
             ClusteredUpdateMismatchedHashFasserts,
             "12851600") {
    const BSONObj preImage = BSON("_id" << 1 << "x" << 100);
    insertClusteredDocument(preImage);

    const BSONObj postImage = BSON("_id" << 1 << "x" << 200);
    const OplogEntry op = withValidationHash(
        makeUpdateDocumentOplogEntry(nextOpTime(), _clusteredNss, BSON("_id" << 1), postImage),
        corrupt(computeUpdateValidationHash(preImage, postImage)));
    std::ignore = runOpSteadyState(op);
}

TEST_F(ClusteredFastPathValidationHashTest, ClusteredDeleteMatchingHashAppliesCleanly) {
    const BSONObj doc = BSON("_id" << 1 << "x" << 100);
    insertClusteredDocument(doc);

    const OplogEntry op = withValidationHash(
        makeDeleteDocumentOplogEntry(nextOpTime(), _clusteredNss, BSON("_id" << 1)),
        computeDocValidationHash(doc));
    ASSERT_OK(runOpSteadyState(op));

    EXPECT_FALSE(clusteredDocumentFor(BSON("_id" << 1)).has_value());
}

DEATH_TEST_F(ClusteredFastPathValidationHashDeathTest,
             ClusteredDeleteMismatchedHashFasserts,
             "12851600") {
    const BSONObj doc = BSON("_id" << 1 << "x" << 100);
    insertClusteredDocument(doc);

    const OplogEntry op = withValidationHash(
        makeDeleteDocumentOplogEntry(nextOpTime(), _clusteredNss, BSON("_id" << 1)),
        corrupt(computeDocValidationHash(doc)));
    std::ignore = runOpSteadyState(op);
}

// A time-series collection is clustered on its bucket documents' OID '_id', so those buckets are
// hashed and verified like any other clustered collection's documents.
TEST_F(VerifyValidationHashTest, TimeseriesBucketInsertMatchingHashAppliesCleanly) {
    const OID bucketId = OID::gen();
    const BSONObj bucket = makeBucketDoc(bucketId, {10});
    const OplogEntry op =
        withValidationHash(makeInsertDocumentOplogEntry(nextOpTime(), _timeseriesNss, bucket),
                           computeDocValidationHash(bucket));
    ASSERT_OK(runOpSteadyState(op));

    assertBucketDocumentIs(bucketId, bucket);
}

DEATH_TEST_F(VerifyValidationHashDeathTest,
             TimeseriesBucketInsertMismatchedHashFasserts,
             "12851600") {
    const BSONObj bucket = makeBucketDoc(OID::gen(), {10});
    const OplogEntry op =
        withValidationHash(makeInsertDocumentOplogEntry(nextOpTime(), _timeseriesNss, bucket),
                           corrupt(computeDocValidationHash(bucket)));
    std::ignore = runOpSteadyState(op);
}

// The record id of a bucket is derived from its OID '_id', which is a different key type from the
// integer _ids the other clustered tests use. An empty field-level diff is what proves the
// derivation found the bucket this node stored.
TEST_F(VerifyValidationHashLogOnlyTest, TimeseriesBucketInsertMismatchedHashOnlyLogs) {
    const OID bucketId = OID::gen();
    const BSONObj bucket = makeBucketDoc(bucketId, {10});
    const OplogEntry op =
        withValidationHash(makeInsertDocumentOplogEntry(nextOpTime(), _timeseriesNss, bucket),
                           corrupt(computeDocValidationHash(bucket)));

    assertOnlyLogsMismatches([&] { return runOpSteadyState(op); }, {insertMismatch(bucket)});

    assertBucketDocumentIs(bucketId, bucket);
}

// Appending a measurement to an open bucket is logged as a $v:2 delta, so the applier derives the
// post-image itself and the hash covers both images.
TEST_F(ClusteredFastPathValidationHashTest, TimeseriesBucketAppendMatchingHashAppliesCleanly) {
    const OID bucketId = OID::gen();
    const BSONObj preImage = makeBucketDoc(bucketId, {10});
    insertBucketDocument(preImage);

    const BSONObj postImage = makeBucketDoc(bucketId, {10, 20});
    const OplogEntry op = withValidationHash(
        makeUpdateDocumentOplogEntry(
            nextOpTime(), _timeseriesNss, BSON("_id" << bucketId), makeDelta(preImage, postImage)),
        computeUpdateValidationHash(preImage, postImage));
    ASSERT_OK(runOpSteadyState(op));

    assertBucketDocumentIs(bucketId, postImage);
}

// Two nodes whose buckets hold different measurements converge on the same post-image once the
// delta is applied, so only the pre-image's contribution to the hash catches the divergence.
DEATH_TEST_F(ClusteredFastPathValidationHashDeathTest,
             TimeseriesBucketAppendDivergentPreImageFasserts,
             "12851600") {
    const OID bucketId = OID::gen();
    const BSONObj localPreImage = makeBucketDoc(bucketId, {10});
    insertBucketDocument(localPreImage);

    const BSONObj primaryPreImage = makeBucketDoc(bucketId, {11});
    const BSONObj sharedPostImage = makeBucketDoc(bucketId, {10, 20});
    const OplogEntry op = withValidationHash(
        makeUpdateDocumentOplogEntry(nextOpTime(),
                                     _timeseriesNss,
                                     BSON("_id" << bucketId),
                                     makeDelta(primaryPreImage, sharedPostImage)),
        computeUpdateValidationHash(primaryPreImage, sharedPostImage));
    std::ignore = runOpSteadyState(op);
}

TEST_F(ClusteredFastPathValidationHashTest, TimeseriesBucketDeleteMatchingHashAppliesCleanly) {
    const OID bucketId = OID::gen();
    const BSONObj bucket = makeBucketDoc(bucketId, {10, 20});
    insertBucketDocument(bucket);

    const OplogEntry op = withValidationHash(
        makeDeleteDocumentOplogEntry(nextOpTime(), _timeseriesNss, BSON("_id" << bucketId)),
        computeDocValidationHash(bucket));
    ASSERT_OK(runOpSteadyState(op));

    EXPECT_FALSE(bucketDocumentFor(bucketId).has_value());
}

// Deriving the record id for the mismatch diagnostics has to apply the collection's default
// collation, exactly as the insert did. An empty field-level diff is what proves it landed on the
// document this node stored rather than on nothing.
TEST_F(VerifyValidationHashLogOnlyTest, CollatedClusteredInsertMismatchedHashOnlyLogs) {
    const BSONObj doc = BSON("_id" << "Alpha" << "x" << 100);
    const OplogEntry op =
        withValidationHash(makeInsertDocumentOplogEntry(nextOpTime(), _collatedNss, doc),
                           corrupt(computeDocValidationHash(doc)));

    assertOnlyLogsMismatches([&] { return runOpSteadyState(op); }, {insertMismatch(doc)});
}

// A string _id takes a different KeyString path from the integer and OID _ids the other tests use.
TEST_F(VerifyValidationHashTest, ClusteredStringIdInsertMatchingHashAppliesCleanly) {
    const BSONObj doc = BSON("_id" << "some-string-id" << "x" << 100);
    const OplogEntry op =
        withValidationHash(makeInsertDocumentOplogEntry(nextOpTime(), _clusteredNss, doc),
                           computeDocValidationHash(doc));
    ASSERT_OK(runOpSteadyState(op));

    assertClusteredDocumentIs(BSON("_id" << "some-string-id"), doc);
}

DEATH_TEST_F(VerifyValidationHashDeathTest,
             ClusteredStringIdInsertMismatchedHashFasserts,
             "12851600") {
    const BSONObj doc = BSON("_id" << "some-string-id" << "x" << 100);
    std::ignore = runOpSteadyState(
        withValidationHash(makeInsertDocumentOplogEntry(nextOpTime(), _clusteredNss, doc),
                           corrupt(computeDocValidationHash(doc))));
}

// config.transactions is clustered on _id, but it is implicitly replicated: the primary's own
// record is written unreplicated and each node derives its own, so the two nodes' documents are
// allowed to differ and a hash comparison over them is meaningless. Its replicated writes must
// carry no hash, or the reaping deletes would fassert a secondary over a by-design divergence.
TEST_F(VerifyValidationHashTest, FalseForImplicitlyReplicatedClusteredCollection) {
    const NamespaceString nss = NamespaceString::kSessionTransactionsTableNamespace;
    {
        CollectionOptions options;
        options.clusteredIndex = clustered_util::makeDefaultClusteredIdIndex();
        createCollection(_opCtx.get(), nss, options);
    }

    const BSONObj doc = BSON("_id" << BSON("id" << UUID::gen()));
    const OplogEntry op = withValidationHash(makeInsertDocumentOplogEntry(nextOpTime(), nss, doc),
                                             computeDocValidationHash(doc));

    auto coll = acquireCollection(
        _opCtx.get(),
        CollectionAcquisitionRequest::fromOpCtx(_opCtx.get(), nss, AcquisitionPrerequisites::kRead),
        MODE_IS);
    // Otherwise the exclusion under test would be doing nothing.
    ASSERT_TRUE(clustered_util::isClusteredOnId(coll.getCollectionPtr()->getClusteredInfo()));
    ASSERT_TRUE(nss.isImplicitlyReplicated());

    EXPECT_FALSE(shouldVerifyFor(_opCtx.get(), nss, OplogApplication::Mode::kSecondary, op));
}

// Resharding materializes its temporary collection at-least-once, committing transiently invalid
// documents that self-heal, so the applier does not verify it. Emission is deliberately not
// excluded: the collection is renamed onto the source namespace keeping its UUID, and the fast
// count store is keyed by UUID, so suppressing its hashes would leave the resharded collection
// permanently without one.
TEST_F(VerifyValidationHashTest, FalseForTemporaryReshardingCollection) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest(
        "test.system.resharding.deadbeef-dead-beef-dead-beefdeadbeef");
    {
        CollectionOptions options;
        options.clusteredIndex = clustered_util::makeDefaultClusteredIdIndex();
        createCollection(_opCtx.get(), nss, options);
    }

    const BSONObj doc = BSON("_id" << 1 << "x" << 100);
    const OplogEntry op = withValidationHash(makeInsertDocumentOplogEntry(nextOpTime(), nss, doc),
                                             computeDocValidationHash(doc));

    // Otherwise the exclusion under test would be doing nothing.
    ASSERT_TRUE(nss.isTemporaryReshardingCollection());
    ASSERT_TRUE(isReplicatedFastCountEligible(nss));

    EXPECT_FALSE(shouldVerifyFor(_opCtx.get(), nss, OplogApplication::Mode::kSecondary, op));
}

// With the by-record-id fast path off, a clustered update is routed through the query system, which
// has no hash check, so a hash this node disagrees with is skipped. This pins the behaviour
// documented on shouldVerifyValidationHash(): if the query path ever grows a check of its own, this
// test should be replaced rather than quietly changing shape.
TEST_F(VerifyValidationHashTest, ClusteredUpdateNotVerifiedWithoutFastPath) {
    const BSONObj preImage = BSON("_id" << 1 << "x" << 100);
    insertClusteredDocument(preImage);

    const BSONObj postImage = BSON("_id" << 1 << "x" << 200);
    const OplogEntry op = withValidationHash(
        makeUpdateDocumentOplogEntry(nextOpTime(), _clusteredNss, BSON("_id" << 1), postImage),
        corrupt(computeUpdateValidationHash(preImage, postImage)));

    assertOnlyLogsMismatches([&] { return runOpSteadyState(op); }, {});

    assertClusteredDocumentIs(BSON("_id" << 1), postImage);
}

TEST_F(VerifyValidationHashTest, ClusteredDeleteNotVerifiedWithoutFastPath) {
    const BSONObj doc = BSON("_id" << 1 << "x" << 100);
    insertClusteredDocument(doc);

    const OplogEntry op = withValidationHash(
        makeDeleteDocumentOplogEntry(nextOpTime(), _clusteredNss, BSON("_id" << 1)),
        corrupt(computeDocValidationHash(doc)));

    assertOnlyLogsMismatches([&] { return runOpSteadyState(op); }, {});

    EXPECT_FALSE(clusteredDocumentFor(BSON("_id" << 1)).has_value());
}

// A clustered insert is verified whether or not the fast path is on, since the insert appliers do
// not go through the query system in the first place.
DEATH_TEST_F(VerifyValidationHashDeathTest, ClusteredInsertVerifiedWithoutFastPath, "12851600") {
    const BSONObj doc = BSON("_id" << 1 << "x" << 100);
    std::ignore = runOpSteadyState(
        withValidationHash(makeInsertDocumentOplogEntry(nextOpTime(), _clusteredNss, doc),
                           corrupt(computeDocValidationHash(doc))));
}

// A provider that mandates both continuous internode validation and the clustered-collection apply
// fast path, with neither feature flag set. Both gates are an OR of the provider and a flag, and
// every other test here drives the flag side; this drives the provider side end to end. Clustered
// collections are where the two meet, since the fast path is what routes their updates and deletes
// past the query system and into the hash check.
class StubProviderRequiringValidationAndClusteredFastPath
    : public StubProviderRequiringContinuousInternodeValidation {
public:
    std::string name() const override {
        return "StubProviderRequiringValidationAndClusteredFastPath";
    }
    bool shouldUseClusteredCollectionOplogFastPath() const override {
        return true;
    }
    bool shouldDisableTransactionUpdateCoalescing() const override {
        return true;
    }
    bool shouldUseReplicatedFastCount() const override {
        return true;
    }
    bool shouldUseReplicatedRecordIds() const override {
        return true;
    }
};

class ProviderGatedValidationHashTest : public VerifyValidationHashTest {
protected:
    void setUp() override {
        VerifyValidationHashTest::setUp();
        rss::ReplicatedStorageService::get(_opCtx->getServiceContext())
            .setPersistenceProvider(
                std::make_unique<StubProviderRequiringValidationAndClusteredFastPath>());
    }

    unittest::ServerParameterGuard _perDocumentFlag{
        "featureFlagContinuousInternodeValidationPerDocument", false};
    unittest::ServerParameterGuard _clusteredFastPathFlag{
        "featureFlagClusteredCollectionOplogApplyFastPath", false};
};
using ProviderGatedValidationHashDeathTest = FatalOnMismatchTest<ProviderGatedValidationHashTest>;

TEST_F(ProviderGatedValidationHashTest, ClusteredWritesVerifiedOnProviderAlone) {
    const BSONObj doc = BSON("_id" << 1 << "x" << 100);
    ASSERT_OK(runOpSteadyState(
        withValidationHash(makeInsertDocumentOplogEntry(nextOpTime(), _clusteredNss, doc),
                           computeDocValidationHash(doc))));
    assertClusteredDocumentIs(BSON("_id" << 1), doc);

    const BSONObj postImage = BSON("_id" << 1 << "x" << 200);
    ASSERT_OK(runOpSteadyState(withValidationHash(
        makeUpdateDocumentOplogEntry(nextOpTime(), _clusteredNss, BSON("_id" << 1), postImage),
        computeUpdateValidationHash(doc, postImage))));
    assertClusteredDocumentIs(BSON("_id" << 1), postImage);

    ASSERT_OK(runOpSteadyState(withValidationHash(
        makeDeleteDocumentOplogEntry(nextOpTime(), _clusteredNss, BSON("_id" << 1)),
        computeDocValidationHash(postImage))));
    EXPECT_FALSE(clusteredDocumentFor(BSON("_id" << 1)).has_value());
}

DEATH_TEST_F(ProviderGatedValidationHashDeathTest,
             ClusteredUpdateMismatchFassertsOnProviderAlone,
             "12851600") {
    const BSONObj preImage = BSON("_id" << 1 << "x" << 100);
    insertClusteredDocument(preImage);

    const BSONObj postImage = BSON("_id" << 1 << "x" << 200);
    std::ignore = runOpSteadyState(withValidationHash(
        makeUpdateDocumentOplogEntry(nextOpTime(), _clusteredNss, BSON("_id" << 1), postImage),
        corrupt(computeUpdateValidationHash(preImage, postImage))));
}

TEST_F(ProviderGatedValidationHashTest, TimeseriesBucketWritesVerifiedOnProviderAlone) {
    const OID bucketId = OID::gen();
    const BSONObj preImage = makeBucketDoc(bucketId, {10});
    ASSERT_OK(runOpSteadyState(
        withValidationHash(makeInsertDocumentOplogEntry(nextOpTime(), _timeseriesNss, preImage),
                           computeDocValidationHash(preImage))));
    assertBucketDocumentIs(bucketId, preImage);

    const BSONObj postImage = makeBucketDoc(bucketId, {10, 20});
    ASSERT_OK(runOpSteadyState(withValidationHash(
        makeUpdateDocumentOplogEntry(
            nextOpTime(), _timeseriesNss, BSON("_id" << bucketId), makeDelta(preImage, postImage)),
        computeUpdateValidationHash(preImage, postImage))));
    assertBucketDocumentIs(bucketId, postImage);
}

DEATH_TEST_F(ProviderGatedValidationHashDeathTest,
             TimeseriesBucketAppendMismatchFassertsOnProviderAlone,
             "12851600") {
    const OID bucketId = OID::gen();
    const BSONObj preImage = makeBucketDoc(bucketId, {10});
    insertBucketDocument(preImage);

    const BSONObj postImage = makeBucketDoc(bucketId, {10, 20});
    std::ignore = runOpSteadyState(withValidationHash(
        makeUpdateDocumentOplogEntry(
            nextOpTime(), _timeseriesNss, BSON("_id" << bucketId), makeDelta(preImage, postImage)),
        corrupt(computeUpdateValidationHash(preImage, postImage))));
}

/**
 * Tests that drive CRUD ops through a transaction's applyOps entry rather than as standalone oplog
 * entries.
 */
class ApplyOpsValidationHashTest : public VerifyValidationHashTest {
protected:
    void setUp() override {
        VerifyValidationHashTest::setUp();
        createCollectionWithUuid(_opCtx.get(), NamespaceString::kSessionTransactionsTableNamespace);
        _workerPool = makeReplWorkerPool();
        _lsid = makeLogicalSessionId(_opCtx.get());
        _oplogApplier = std::make_unique<OplogApplierImpl>(
            /*executor=*/nullptr,
            /*oplogBuffer=*/nullptr,
            &noopOplogApplierObserver,
            ReplicationCoordinator::get(_opCtx.get()),
            getConsistencyMarkers(),
            getStorageInterface(),
            OplogApplier::Options(OplogApplication::Mode::kSecondary, false),
            _workerPool.get());
    }

    /**
     * Builds an inner transaction operation carrying a recordId and a document validation hash.
     * 'object2' is the update's _id query and is left unset for inserts and deletes.
     */
    ReplOperation makeInnerOp(OpTypeEnum opType,
                              const BSONObj& object,
                              boost::optional<BSONObj> object2,
                              const RecordId& rid,
                              CollectionHash hash) {
        ReplOperation op;
        op.setOpType(opType);
        op.setNss(_nss);
        op.setUuid(_uuid);
        op.setObject(object);
        if (object2) {
            op.setObject2(*object2);
        }
        op.setRecordId(rid);

        SingleOpSizeMetadata sizeMetadata;
        sizeMetadata.setH(hash);
        op.setSizeMetadata(OplogEntrySizeMetadata{sizeMetadata});
        return op;
    }

    /**
     * Builds an inner transaction operation on the clustered collection 'nss', carrying a document
     * validation hash and no record id, which is how a clustered collection's operations are
     * logged. 'object2' is the update's _id query and is left unset for inserts and deletes.
     */
    ReplOperation makeClusteredInnerOp(const NamespaceString& nss,
                                       const UUID& uuid,
                                       OpTypeEnum opType,
                                       const BSONObj& object,
                                       boost::optional<BSONObj> object2,
                                       CollectionHash hash) {
        ReplOperation op;
        op.setOpType(opType);
        op.setNss(nss);
        op.setUuid(uuid);
        op.setObject(object);
        if (object2) {
            op.setObject2(*object2);
        }

        SingleOpSizeMetadata sizeMetadata;
        sizeMetadata.setH(hash);
        op.setSizeMetadata(OplogEntrySizeMetadata{sizeMetadata});
        return op;
    }

    /**
     * The documents of the mixed-CRUD batch built by makeCorruptedMixedCrudOps().
     */
    struct MixedCrudDocs {
        RecordId updateRid{1};
        RecordId deleteRid{2};
        RecordId insertRid{3};
        BSONObj updatePreImage = BSON("_id" << 1 << "x" << 100);
        BSONObj updatePostImage = BSON("_id" << 1 << "x" << 150);
        BSONObj deleteDoc = BSON("_id" << 2 << "x" << 200);
        BSONObj insertDoc = BSON("_id" << 3 << "arr" << BSON_ARRAY(1 << 2));
    };

    /**
     * Seeds the update's pre-image and the delete's target, then returns an insert, an update and a
     * delete over 'docs', each carrying a hash this node disagrees with.
     */
    std::vector<ReplOperation> makeCorruptedMixedCrudOps(const MixedCrudDocs& docs) {
        insertDocumentAtRecordId(_opCtx.get(), _nss, docs.updatePreImage, docs.updateRid);
        insertDocumentAtRecordId(_opCtx.get(), _nss, docs.deleteDoc, docs.deleteRid);

        return {makeInnerOp(OpTypeEnum::kInsert,
                            docs.insertDoc,
                            boost::none,
                            docs.insertRid,
                            corrupt(computeDocValidationHash(docs.insertDoc))),
                makeInnerOp(OpTypeEnum::kUpdate,
                            docs.updatePostImage,
                            BSON("_id" << 1),
                            docs.updateRid,
                            corrupt(computeUpdateValidationHash(docs.updatePreImage,
                                                                docs.updatePostImage))),
                makeInnerOp(OpTypeEnum::kDelete,
                            BSON("_id" << 2),
                            boost::none,
                            docs.deleteRid,
                            corrupt(computeDocValidationHash(docs.deleteDoc)))};
    }

    /**
     * Asserts that every op of a makeCorruptedMixedCrudOps() batch landed on disk.
     */
    void assertMixedCrudOpsApplied(const MixedCrudDocs& docs) {
        assertDocumentIs(docs.updateRid, docs.updatePostImage);
        assertNoDocumentAt(docs.deleteRid);
        assertDocumentIs(docs.insertRid, docs.insertDoc);
    }

    /**
     * The mismatches expected from a makeCorruptedMixedCrudOps() batch.
     */
    std::vector<ExpectedMismatch> mixedCrudMismatches(const MixedCrudDocs& docs) {
        return {insertMismatch(docs.insertDoc),
                updateMismatch(docs.updatePreImage, docs.updatePostImage),
                deleteMismatch(docs.deleteDoc)};
    }

    OperationSessionInfo sessionInfo() const {
        OperationSessionInfo sessionInfo;
        sessionInfo.setSessionId(_lsid);
        sessionInfo.setTxnNumber(_txnNum);
        return sessionInfo;
    }

    /**
     * Applies 'entries' as one oplog batch in steady-state secondary mode. This routes through the
     * real applier.
     */
    Status applyBatch(std::vector<OplogEntry> entries) {
        getStorageInterface()->oplogDiskLocRegister(
            _opCtx.get(), entries.back().getTimestamp(), true);
        return _oplogApplier->applyOplogBatch(_opCtx.get(), std::move(entries)).getStatus();
    }

    std::unique_ptr<ThreadPool> _workerPool;
    std::unique_ptr<OplogApplierImpl> _oplogApplier;
    LogicalSessionId _lsid;
    TxnNumber _txnNum = 1;
};

/**
 * Tests that drive CRUD ops through a transaction's applyOps entry rather than as standalone oplog
 * entries.
 */
class TransactionValidationHashTest : public ApplyOpsValidationHashTest {
protected:
    /**
     * Applies 'ops' as one batch in steady-state secondary mode, wrapped in a single applyOps
     * entry. With 'multiOpType' unset, the entry is a committed unprepared transaction. Setting it
     * makes the entry a batched write (kApplyOpsAppliedSeparately makes ops applied independently
     * of each other, or kApplyOpsAppliedAtomically for an atomic batch).
     */
    Status runTransactionSteadyState(
        std::vector<ReplOperation> ops,
        boost::optional<MultiOplogEntryType> multiOpType = boost::none) {
        const boost::optional<OpTime> prevWriteOpTime =
            multiOpType ? boost::make_optional(OpTime()) : boost::none;
        return applyBatch({makeApplyOpsOplogEntry(nextOpTime(),
                                                  std::move(ops),
                                                  sessionInfo(),
                                                  Date_t::now(),
                                                  {StmtId(0)},
                                                  prevWriteOpTime,
                                                  multiOpType)});
    }
};

using TransactionValidationHashDeathTest = FatalOnMismatchTest<TransactionValidationHashTest>;
using TransactionValidationHashLogOnlyTest = LogOnlyMismatchTest<TransactionValidationHashTest>;

// An insert, an update and a delete batched into one transaction, each carrying its own hash.
TEST_F(TransactionValidationHashTest, TransactionMixedCrudMatchingHashesApplyCleanly) {
    const RecordId updateRid(1);
    const RecordId deleteRid(2);
    const RecordId insertRid(3);

    const BSONObj updatePreImage = BSON("_id" << 1 << "x" << 100);
    const BSONObj deleteDoc = BSON("_id" << 2 << "x" << 200);
    insertDocumentAtRecordId(_opCtx.get(), _nss, updatePreImage, updateRid);
    insertDocumentAtRecordId(_opCtx.get(), _nss, deleteDoc, deleteRid);

    const BSONObj updatePostImage = BSON("_id" << 1 << "x" << 150);
    const BSONObj insertDoc = BSON("_id" << 3 << "arr" << BSON_ARRAY(1 << 2));

    ASSERT_OK(runTransactionSteadyState(
        {makeInnerOp(OpTypeEnum::kInsert,
                     insertDoc,
                     boost::none,
                     insertRid,
                     computeDocValidationHash(insertDoc)),
         makeInnerOp(OpTypeEnum::kUpdate,
                     updatePostImage,
                     BSON("_id" << 1),
                     updateRid,
                     computeUpdateValidationHash(updatePreImage, updatePostImage)),
         makeInnerOp(OpTypeEnum::kDelete,
                     BSON("_id" << 2),
                     boost::none,
                     deleteRid,
                     computeDocValidationHash(deleteDoc))}));

    ASSERT_TRUE(documentExistsAtRecordId(_opCtx.get(), _nss, updateRid));
    ASSERT_BSONOBJ_EQ(updatePostImage, *documentAtRecordId(_opCtx.get(), _nss, updateRid));
    EXPECT_FALSE(documentExistsAtRecordId(_opCtx.get(), _nss, deleteRid));
    ASSERT_TRUE(documentExistsAtRecordId(_opCtx.get(), _nss, insertRid));
    ASSERT_BSONOBJ_EQ(insertDoc, *documentAtRecordId(_opCtx.get(), _nss, insertRid));
}

DEATH_TEST_F(TransactionValidationHashDeathTest,
             TransactionUpdateMismatchedHashFasserts,
             "12851600") {
    const RecordId rid(1);
    const BSONObj preImage = BSON("_id" << 1 << "x" << 100);
    insertDocumentAtRecordId(_opCtx.get(), _nss, preImage, rid);

    const BSONObj postImage = BSON("_id" << 1 << "x" << 200);
    const CollectionHash wrongHash =
        computeUpdateValidationHash(preImage, postImage) ^ CollectionHash { 1 };
    std::ignore = runTransactionSteadyState(
        {makeInnerOp(OpTypeEnum::kUpdate, postImage, BSON("_id" << 1), rid, wrongHash)});
}

DEATH_TEST_F(TransactionValidationHashDeathTest,
             TransactionInsertMismatchedHashFasserts,
             "12851600") {
    const RecordId rid(1);
    const BSONObj insertDoc = BSON("_id" << 1 << "x" << 100);
    const CollectionHash wrongHash = computeDocValidationHash(insertDoc) ^ CollectionHash { 1 };

    std::ignore = runTransactionSteadyState(
        {makeInnerOp(OpTypeEnum::kInsert, insertDoc, boost::none, rid, wrongHash)});
}

DEATH_TEST_F(TransactionValidationHashDeathTest,
             TransactionDeleteMismatchedHashFasserts,
             "12851600") {
    const RecordId rid(1);
    const BSONObj doc = BSON("_id" << 1 << "x" << 100);
    insertDocumentAtRecordId(_opCtx.get(), _nss, doc, rid);

    const CollectionHash wrongHash = computeDocValidationHash(doc) ^ CollectionHash { 1 };
    std::ignore = runTransactionSteadyState(
        {makeInnerOp(OpTypeEnum::kDelete, BSON("_id" << 1), boost::none, rid, wrongHash)});
}

// A wrong hash on an inner op does not abort the transaction: each mismatch is reported separately
// and every op still commits.
TEST_F(TransactionValidationHashLogOnlyTest, TransactionMixedCrudMismatchedHashesOnlyLog) {
    const MixedCrudDocs docs;
    const std::vector<ReplOperation> ops = makeCorruptedMixedCrudOps(docs);

    assertOnlyLogsMismatches([&] { return runTransactionSteadyState(ops); },
                             mixedCrudMismatches(docs));

    assertMixedCrudOpsApplied(docs);
}

// A batched write tagged kApplyOpsAppliedSeparately. The inner ops keep their own hashes, so the
// check behaves exactly as it does for a transaction's applyOps entry.
TEST_F(TransactionValidationHashTest, BatchedWriteUpdatesMatchingHashesApplyCleanly) {
    const RecordId rid1(1);
    const RecordId rid2(2);
    const BSONObj preImage1 = BSON("_id" << 1 << "x" << 100);
    const BSONObj preImage2 = BSON("_id" << 2 << "x" << 300);
    insertDocumentAtRecordId(_opCtx.get(), _nss, preImage1, rid1);
    insertDocumentAtRecordId(_opCtx.get(), _nss, preImage2, rid2);

    const BSONObj postImage1 = BSON("_id" << 1 << "x" << 200);
    const BSONObj postImage2 = BSON("_id" << 2 << "x" << 400);

    ASSERT_OK(
        runTransactionSteadyState({makeInnerOp(OpTypeEnum::kUpdate,
                                               postImage1,
                                               BSON("_id" << 1),
                                               rid1,
                                               computeUpdateValidationHash(preImage1, postImage1)),
                                   makeInnerOp(OpTypeEnum::kUpdate,
                                               postImage2,
                                               BSON("_id" << 2),
                                               rid2,
                                               computeUpdateValidationHash(preImage2, postImage2))},
                                  MultiOplogEntryType::kApplyOpsAppliedSeparately));

    ASSERT_TRUE(documentExistsAtRecordId(_opCtx.get(), _nss, rid1));
    ASSERT_BSONOBJ_EQ(postImage1, *documentAtRecordId(_opCtx.get(), _nss, rid1));
    ASSERT_TRUE(documentExistsAtRecordId(_opCtx.get(), _nss, rid2));
    ASSERT_BSONOBJ_EQ(postImage2, *documentAtRecordId(_opCtx.get(), _nss, rid2));
}

// A kApplyOpsAppliedAtomically batch whose second op updates the document its first op inserted.
// The update's pre-image is therefore produced earlier within the same batch, so its hash is only
// correct if the ops are applied in order and each one sees the preceding one's write.
TEST_F(TransactionValidationHashTest, BatchedWriteUpdateOfEarlierInsertMatchingHashAppliesCleanly) {
    const RecordId rid(1);
    const BSONObj insertedDoc = BSON("_id" << 1 << "x" << 100);
    const BSONObj postImage = BSON("_id" << 1 << "x" << 200);

    ASSERT_OK(runTransactionSteadyState(
        {makeInnerOp(OpTypeEnum::kInsert,
                     insertedDoc,
                     boost::none,
                     rid,
                     computeDocValidationHash(insertedDoc)),
         makeInnerOp(OpTypeEnum::kUpdate,
                     postImage,
                     BSON("_id" << 1),
                     rid,
                     computeUpdateValidationHash(insertedDoc, postImage))},
        MultiOplogEntryType::kApplyOpsAppliedAtomically));

    ASSERT_TRUE(documentExistsAtRecordId(_opCtx.get(), _nss, rid));
    ASSERT_BSONOBJ_EQ(postImage, *documentAtRecordId(_opCtx.get(), _nss, rid));
}

DEATH_TEST_F(TransactionValidationHashDeathTest, BatchedWriteMismatchedHashFasserts, "12851600") {
    const RecordId rid(1);
    const BSONObj preImage = BSON("_id" << 1 << "x" << 100);
    insertDocumentAtRecordId(_opCtx.get(), _nss, preImage, rid);

    const BSONObj postImage = BSON("_id" << 1 << "x" << 200);
    const CollectionHash wrongHash =
        computeUpdateValidationHash(preImage, postImage) ^ CollectionHash { 1 };
    std::ignore = runTransactionSteadyState(
        {makeInnerOp(OpTypeEnum::kUpdate, postImage, BSON("_id" << 1), rid, wrongHash)},
        MultiOplogEntryType::kApplyOpsAppliedSeparately);
}

TEST_F(TransactionValidationHashTest, BatchedWriteInsertAndDeleteMatchingHashesApplyCleanly) {
    const RecordId deleteRid(1);
    const RecordId insertRid(2);

    const BSONObj deleteDoc = BSON("_id" << 1 << "x" << 100);
    insertDocumentAtRecordId(_opCtx.get(), _nss, deleteDoc, deleteRid);

    const BSONObj insertDoc = BSON("_id" << 2 << "x" << 200);

    ASSERT_OK(runTransactionSteadyState({makeInnerOp(OpTypeEnum::kInsert,
                                                     insertDoc,
                                                     boost::none,
                                                     insertRid,
                                                     computeDocValidationHash(insertDoc)),
                                         makeInnerOp(OpTypeEnum::kDelete,
                                                     BSON("_id" << 1),
                                                     boost::none,
                                                     deleteRid,
                                                     computeDocValidationHash(deleteDoc))},
                                        MultiOplogEntryType::kApplyOpsAppliedSeparately));

    EXPECT_FALSE(documentExistsAtRecordId(_opCtx.get(), _nss, deleteRid));
    ASSERT_TRUE(documentExistsAtRecordId(_opCtx.get(), _nss, insertRid));
    ASSERT_BSONOBJ_EQ(insertDoc, *documentAtRecordId(_opCtx.get(), _nss, insertRid));
}

/**
 * For prepared transactions, each inner ops are applied when the prepare entry is applied. Each
 * inner op's hash is checked during the prepare batch.
 */
class PreparedTransactionValidationHashTest : public ApplyOpsValidationHashTest {
protected:
    /**
     * Applies 'ops' as a prepared transaction in steady-state secondary mode. The prepare and the
     * commit must be separate batches: the transaction has to be left in the prepared state before
     * the commit entry arrives, and it is the commit batch that applies the inner ops.
     */
    Status runPreparedTransactionSteadyState(std::vector<ReplOperation> ops) {
        const OplogEntry prepareEntry = makeApplyOpsOplogEntry(nextOpTime(),
                                                               std::move(ops),
                                                               sessionInfo(),
                                                               Date_t::now(),
                                                               {StmtId(0)},
                                                               OpTime(),
                                                               /*multiOpType=*/boost::none,
                                                               ApplyOpsType::kPrepare);
        const OplogEntry commitEntry = makeCommandOplogEntryWithSessionInfoAndStmtIds(
            nextOpTime(),
            _nss,
            BSON("commitTransaction" << 1 << "commitTimestamp" << prepareEntry.getTimestamp()),
            _lsid,
            _txnNum,
            {StmtId(1)},
            prepareEntry.getOpTime());

        const Status prepareStatus = applyBatch({prepareEntry});
        if (!prepareStatus.isOK()) {
            return prepareStatus;
        }
        return applyBatch({commitEntry});
    }
};

using PreparedTransactionValidationHashDeathTest =
    FatalOnMismatchTest<PreparedTransactionValidationHashTest>;
using PreparedTransactionValidationHashLogOnlyTest =
    LogOnlyMismatchTest<PreparedTransactionValidationHashTest>;

TEST_F(PreparedTransactionValidationHashTest,
       PreparedTransactionMixedCrudMatchingHashesApplyCleanly) {
    const RecordId updateRid(1);
    const RecordId deleteRid(2);
    const RecordId insertRid(3);

    const BSONObj updatePreImage = BSON("_id" << 1 << "x" << 100);
    const BSONObj deleteDoc = BSON("_id" << 2 << "x" << 200);
    insertDocumentAtRecordId(_opCtx.get(), _nss, updatePreImage, updateRid);
    insertDocumentAtRecordId(_opCtx.get(), _nss, deleteDoc, deleteRid);

    const BSONObj updatePostImage = BSON("_id" << 1 << "x" << 200);
    const BSONObj insertDoc = BSON("_id" << 3 << "y" << 5);

    ASSERT_OK(runPreparedTransactionSteadyState(
        {makeInnerOp(OpTypeEnum::kUpdate,
                     updatePostImage,
                     BSON("_id" << 1),
                     updateRid,
                     computeUpdateValidationHash(updatePreImage, updatePostImage)),
         makeInnerOp(OpTypeEnum::kInsert,
                     insertDoc,
                     boost::none,
                     insertRid,
                     computeDocValidationHash(insertDoc)),
         makeInnerOp(OpTypeEnum::kDelete,
                     BSON("_id" << 2),
                     boost::none,
                     deleteRid,
                     computeDocValidationHash(deleteDoc))}));

    ASSERT_TRUE(documentExistsAtRecordId(_opCtx.get(), _nss, updateRid));
    ASSERT_BSONOBJ_EQ(updatePostImage, *documentAtRecordId(_opCtx.get(), _nss, updateRid));
    EXPECT_FALSE(documentExistsAtRecordId(_opCtx.get(), _nss, deleteRid));
    ASSERT_TRUE(documentExistsAtRecordId(_opCtx.get(), _nss, insertRid));
    ASSERT_BSONOBJ_EQ(insertDoc, *documentAtRecordId(_opCtx.get(), _nss, insertRid));
}

// A wrong hash on an inner op should be fatal, rather than the check being skipped.
DEATH_TEST_F(PreparedTransactionValidationHashDeathTest,
             PreparedTransactionUpdateMismatchedHashFasserts,
             "12851600") {
    const RecordId rid(1);
    const BSONObj preImage = BSON("_id" << 1 << "x" << 100);
    insertDocumentAtRecordId(_opCtx.get(), _nss, preImage, rid);

    const BSONObj postImage = BSON("_id" << 1 << "x" << 200);
    const CollectionHash wrongHash =
        computeUpdateValidationHash(preImage, postImage) ^ CollectionHash { 1 };
    std::ignore = runPreparedTransactionSteadyState(
        {makeInnerOp(OpTypeEnum::kUpdate, postImage, BSON("_id" << 1), rid, wrongHash)});
}

DEATH_TEST_F(PreparedTransactionValidationHashDeathTest,
             PreparedTransactionInsertMismatchedHashFasserts,
             "12851600") {
    const RecordId rid(1);
    const BSONObj insertDoc = BSON("_id" << 1 << "x" << 100);
    const CollectionHash wrongHash = computeDocValidationHash(insertDoc) ^ CollectionHash { 1 };

    std::ignore = runPreparedTransactionSteadyState(
        {makeInnerOp(OpTypeEnum::kInsert, insertDoc, boost::none, rid, wrongHash)});
}

DEATH_TEST_F(PreparedTransactionValidationHashDeathTest,
             PreparedTransactionDeleteMismatchedHashFasserts,
             "12851600") {
    const RecordId rid(1);
    const BSONObj doc = BSON("_id" << 1 << "x" << 100);
    insertDocumentAtRecordId(_opCtx.get(), _nss, doc, rid);

    const CollectionHash wrongHash = computeDocValidationHash(doc) ^ CollectionHash { 1 };
    std::ignore = runPreparedTransactionSteadyState(
        {makeInnerOp(OpTypeEnum::kDelete, BSON("_id" << 1), boost::none, rid, wrongHash)});
}

// A wrong hash on an inner op does not prevent the prepared transaction from committing.
TEST_F(PreparedTransactionValidationHashLogOnlyTest,
       PreparedTransactionMixedCrudMismatchedHashesOnlyLog) {
    const MixedCrudDocs docs;
    const std::vector<ReplOperation> ops = makeCorruptedMixedCrudOps(docs);

    assertOnlyLogsMismatches([&] { return runPreparedTransactionSteadyState(ops); },
                             mixedCrudMismatches(docs));

    assertMixedCrudOpsApplied(docs);
}

/**
 * Ensure the xxHash library does not change its output for known inputs, so that the document
 * validation hash is stable across versions. xxHash branches its implementation based on the input
 * size, so we test documents of different sizes to cover all the code paths.
 *
 */
class DocValidationHashKnownAnswerTest : public unittest::Test {
protected:
    /**
     * Asserts that 'doc' has exactly the expected on-disk bytes and hashes to the expected value.
     */
    void assertKnownHash(const BSONObj& doc,
                         std::string_view expectedHex,
                         CollectionHash expectedHash) {
        EXPECT_EQ(hexblob::encodeLower(std::string_view(doc.objdata(), doc.objsize())),
                  expectedHex);
        EXPECT_EQ(computeDocValidationHash(doc), expectedHash);
    }
};

// Sized to land in xxHash's 0-to-16-byte path.
TEST_F(DocValidationHashKnownAnswerTest, TinyDoc) {
    assertKnownHash(
        BSON("a" << 1), "0c0000001061000100000000", CollectionHash{8182952154619646941LL});
}

// Sized to land in xxHash's 17-to-128-byte path.
TEST_F(DocValidationHashKnownAnswerTest, SmallDoc) {
    assertKnownHash(BSON("_id" << 1 << "x" << 100 << "s"
                               << "abc"),
                    "20000000105f6964000100000010780064000000027300040000006162630000",
                    CollectionHash{0xbd3b'9c82'62f0'11f1ULL});
}

// Sized to land in xxHash's 129-to-240-byte path.
TEST_F(DocValidationHashKnownAnswerTest, MediumDoc) {
    const BSONObj doc = BSON("_id" << 5 << "pad" << std::string(150, 'z'));
    EXPECT_EQ(doc.objsize(), 174);
    EXPECT_EQ(computeDocValidationHash(doc), CollectionHash{3310436893767801287LL});
}

// Sized to land in xxHash's over-240-byte path.
TEST_F(DocValidationHashKnownAnswerTest, LargeDoc) {
    const BSONObj doc = BSON("_id" << 4 << "pad" << std::string(2576, 'm'));
    EXPECT_EQ(doc.objsize(), 2600);
    EXPECT_EQ(computeDocValidationHash(doc), CollectionHash{7043491338923751776LL});
}

TEST_F(DocValidationHashKnownAnswerTest, UpdateHashIsXorOfDocHashes) {
    const BSONObj preImage = BSON("_id" << 1 << "x" << 100);
    const BSONObj postImage = BSON("_id" << 1 << "x" << 200);
    EXPECT_EQ(computeUpdateValidationHash(preImage, postImage),
              computeDocValidationHash(preImage) ^ computeDocValidationHash(postImage));

    // XOR-ing is symmetric.
    EXPECT_EQ(computeUpdateValidationHash(preImage, postImage),
              computeUpdateValidationHash(postImage, preImage));
    EXPECT_EQ(computeUpdateValidationHash(preImage, preImage), CollectionHash{0});
}

// Transactions and prepared transactions over clustered and time-series collections. Their
// inner ops carry no record id, so the applier derives it from the document, and their updates and
// deletes need the by-record-id apply fast path to reach the hash check at all.
class ClusteredTransactionValidationHashTest : public TransactionValidationHashTest {
protected:
    unittest::ServerParameterGuard _clusteredFastPathFlag{
        "featureFlagClusteredCollectionOplogApplyFastPath", true};
};
using ClusteredTransactionValidationHashDeathTest =
    FatalOnMismatchTest<ClusteredTransactionValidationHashTest>;
using ClusteredTransactionValidationHashLogOnlyTest =
    LogOnlyMismatchTest<ClusteredTransactionValidationHashTest>;

TEST_F(ClusteredTransactionValidationHashTest, ClusteredMixedCrudMatchingHashesApplyCleanly) {
    const BSONObj updatePreImage = BSON("_id" << 1 << "x" << 100);
    const BSONObj deleteDoc = BSON("_id" << 2 << "x" << 200);
    insertClusteredDocument(updatePreImage);
    insertClusteredDocument(deleteDoc);

    const BSONObj updatePostImage = BSON("_id" << 1 << "x" << 150);
    const BSONObj insertDoc = BSON("_id" << 3 << "arr" << BSON_ARRAY(1 << 2));

    ASSERT_OK(runTransactionSteadyState(
        {makeClusteredInnerOp(_clusteredNss,
                              _clusteredUuid,
                              OpTypeEnum::kInsert,
                              insertDoc,
                              boost::none,
                              computeDocValidationHash(insertDoc)),
         makeClusteredInnerOp(_clusteredNss,
                              _clusteredUuid,
                              OpTypeEnum::kUpdate,
                              updatePostImage,
                              BSON("_id" << 1),
                              computeUpdateValidationHash(updatePreImage, updatePostImage)),
         makeClusteredInnerOp(_clusteredNss,
                              _clusteredUuid,
                              OpTypeEnum::kDelete,
                              BSON("_id" << 2),
                              boost::none,
                              computeDocValidationHash(deleteDoc))}));

    assertClusteredDocumentIs(BSON("_id" << 1), updatePostImage);
    EXPECT_FALSE(clusteredDocumentFor(BSON("_id" << 2)).has_value());
    assertClusteredDocumentIs(BSON("_id" << 3), insertDoc);
}

DEATH_TEST_F(ClusteredTransactionValidationHashDeathTest,
             ClusteredTransactionInsertMismatchedHashFasserts,
             "12851600") {
    const BSONObj insertDoc = BSON("_id" << 1 << "x" << 100);
    std::ignore = runTransactionSteadyState(
        {makeClusteredInnerOp(_clusteredNss,
                              _clusteredUuid,
                              OpTypeEnum::kInsert,
                              insertDoc,
                              boost::none,
                              corrupt(computeDocValidationHash(insertDoc)))});
}

DEATH_TEST_F(ClusteredTransactionValidationHashDeathTest,
             ClusteredTransactionUpdateMismatchedHashFasserts,
             "12851600") {
    const BSONObj preImage = BSON("_id" << 1 << "x" << 100);
    insertClusteredDocument(preImage);

    const BSONObj postImage = BSON("_id" << 1 << "x" << 200);
    std::ignore = runTransactionSteadyState(
        {makeClusteredInnerOp(_clusteredNss,
                              _clusteredUuid,
                              OpTypeEnum::kUpdate,
                              postImage,
                              BSON("_id" << 1),
                              corrupt(computeUpdateValidationHash(preImage, postImage)))});
}

DEATH_TEST_F(ClusteredTransactionValidationHashDeathTest,
             ClusteredTransactionDeleteMismatchedHashFasserts,
             "12851600") {
    const BSONObj doc = BSON("_id" << 1 << "x" << 100);
    insertClusteredDocument(doc);

    std::ignore =
        runTransactionSteadyState({makeClusteredInnerOp(_clusteredNss,
                                                        _clusteredUuid,
                                                        OpTypeEnum::kDelete,
                                                        BSON("_id" << 1),
                                                        boost::none,
                                                        corrupt(computeDocValidationHash(doc)))});
}

// Every mismatch in a clustered transaction is reported separately, and every op still commits.
TEST_F(ClusteredTransactionValidationHashLogOnlyTest,
       ClusteredTransactionMixedCrudMismatchedHashesOnlyLog) {
    const BSONObj updatePreImage = BSON("_id" << 1 << "x" << 100);
    const BSONObj deleteDoc = BSON("_id" << 2 << "x" << 200);
    insertClusteredDocument(updatePreImage);
    insertClusteredDocument(deleteDoc);

    const BSONObj updatePostImage = BSON("_id" << 1 << "x" << 150);
    const BSONObj insertDoc = BSON("_id" << 3 << "arr" << BSON_ARRAY(1 << 2));

    const std::vector<ReplOperation> ops = {
        makeClusteredInnerOp(_clusteredNss,
                             _clusteredUuid,
                             OpTypeEnum::kInsert,
                             insertDoc,
                             boost::none,
                             corrupt(computeDocValidationHash(insertDoc))),
        makeClusteredInnerOp(_clusteredNss,
                             _clusteredUuid,
                             OpTypeEnum::kUpdate,
                             updatePostImage,
                             BSON("_id" << 1),
                             corrupt(computeUpdateValidationHash(updatePreImage, updatePostImage))),
        makeClusteredInnerOp(_clusteredNss,
                             _clusteredUuid,
                             OpTypeEnum::kDelete,
                             BSON("_id" << 2),
                             boost::none,
                             corrupt(computeDocValidationHash(deleteDoc)))};

    assertOnlyLogsMismatches([&] { return runTransactionSteadyState(ops); },
                             {insertMismatch(insertDoc),
                              updateMismatch(updatePreImage, updatePostImage),
                              deleteMismatch(deleteDoc)});

    assertClusteredDocumentIs(BSON("_id" << 1), updatePostImage);
    EXPECT_FALSE(clusteredDocumentFor(BSON("_id" << 2)).has_value());
    assertClusteredDocumentIs(BSON("_id" << 3), insertDoc);
}

// A batched write over a clustered collection, tagged kApplyOpsAppliedSeparately.
TEST_F(ClusteredTransactionValidationHashTest, ClusteredBatchedWriteMatchingHashesApplyCleanly) {
    const BSONObj preImage = BSON("_id" << 1 << "x" << 100);
    insertClusteredDocument(preImage);

    const BSONObj postImage = BSON("_id" << 1 << "x" << 200);
    const BSONObj insertDoc = BSON("_id" << 2 << "x" << 300);

    ASSERT_OK(runTransactionSteadyState(
        {makeClusteredInnerOp(_clusteredNss,
                              _clusteredUuid,
                              OpTypeEnum::kUpdate,
                              postImage,
                              BSON("_id" << 1),
                              computeUpdateValidationHash(preImage, postImage)),
         makeClusteredInnerOp(_clusteredNss,
                              _clusteredUuid,
                              OpTypeEnum::kInsert,
                              insertDoc,
                              boost::none,
                              computeDocValidationHash(insertDoc))},
        MultiOplogEntryType::kApplyOpsAppliedSeparately));

    assertClusteredDocumentIs(BSON("_id" << 1), postImage);
    assertClusteredDocumentIs(BSON("_id" << 2), insertDoc);
}

TEST_F(ClusteredTransactionValidationHashTest,
       TimeseriesBucketTransactionMatchingHashesApplyCleanly) {
    const OID appendedId = OID::gen();
    const OID deletedId = OID::gen();
    const BSONObj appendPreImage = makeBucketDoc(appendedId, {10});
    const BSONObj deletedBucket = makeBucketDoc(deletedId, {30});
    insertBucketDocument(appendPreImage);
    insertBucketDocument(deletedBucket);

    const OID insertedId = OID::gen();
    const BSONObj insertedBucket = makeBucketDoc(insertedId, {40});
    const BSONObj appendPostImage = makeBucketDoc(appendedId, {10, 20});

    ASSERT_OK(runTransactionSteadyState(
        {makeClusteredInnerOp(_timeseriesNss,
                              _timeseriesUuid,
                              OpTypeEnum::kInsert,
                              insertedBucket,
                              boost::none,
                              computeDocValidationHash(insertedBucket)),
         makeClusteredInnerOp(_timeseriesNss,
                              _timeseriesUuid,
                              OpTypeEnum::kUpdate,
                              makeDelta(appendPreImage, appendPostImage),
                              BSON("_id" << appendedId),
                              computeUpdateValidationHash(appendPreImage, appendPostImage)),
         makeClusteredInnerOp(_timeseriesNss,
                              _timeseriesUuid,
                              OpTypeEnum::kDelete,
                              BSON("_id" << deletedId),
                              boost::none,
                              computeDocValidationHash(deletedBucket))}));

    assertBucketDocumentIs(insertedId, insertedBucket);
    assertBucketDocumentIs(appendedId, appendPostImage);
    EXPECT_FALSE(bucketDocumentFor(deletedId).has_value());
}

DEATH_TEST_F(ClusteredTransactionValidationHashDeathTest,
             TimeseriesBucketTransactionAppendMismatchedHashFasserts,
             "12851600") {
    const OID bucketId = OID::gen();
    const BSONObj preImage = makeBucketDoc(bucketId, {10});
    insertBucketDocument(preImage);

    const BSONObj postImage = makeBucketDoc(bucketId, {10, 20});
    std::ignore = runTransactionSteadyState(
        {makeClusteredInnerOp(_timeseriesNss,
                              _timeseriesUuid,
                              OpTypeEnum::kUpdate,
                              makeDelta(preImage, postImage),
                              BSON("_id" << bucketId),
                              corrupt(computeUpdateValidationHash(preImage, postImage)))});
}

class ClusteredPreparedTransactionValidationHashTest
    : public PreparedTransactionValidationHashTest {
protected:
    unittest::ServerParameterGuard _clusteredFastPathFlag{
        "featureFlagClusteredCollectionOplogApplyFastPath", true};
};
using ClusteredPreparedTransactionValidationHashDeathTest =
    FatalOnMismatchTest<ClusteredPreparedTransactionValidationHashTest>;

TEST_F(ClusteredPreparedTransactionValidationHashTest,
       ClusteredMixedCrudMatchingHashesApplyCleanly) {
    const BSONObj updatePreImage = BSON("_id" << 1 << "x" << 100);
    const BSONObj deleteDoc = BSON("_id" << 2 << "x" << 200);
    insertClusteredDocument(updatePreImage);
    insertClusteredDocument(deleteDoc);

    const BSONObj updatePostImage = BSON("_id" << 1 << "x" << 200);
    const BSONObj insertDoc = BSON("_id" << 3 << "y" << 5);

    ASSERT_OK(runPreparedTransactionSteadyState(
        {makeClusteredInnerOp(_clusteredNss,
                              _clusteredUuid,
                              OpTypeEnum::kUpdate,
                              updatePostImage,
                              BSON("_id" << 1),
                              computeUpdateValidationHash(updatePreImage, updatePostImage)),
         makeClusteredInnerOp(_clusteredNss,
                              _clusteredUuid,
                              OpTypeEnum::kInsert,
                              insertDoc,
                              boost::none,
                              computeDocValidationHash(insertDoc)),
         makeClusteredInnerOp(_clusteredNss,
                              _clusteredUuid,
                              OpTypeEnum::kDelete,
                              BSON("_id" << 2),
                              boost::none,
                              computeDocValidationHash(deleteDoc))}));

    assertClusteredDocumentIs(BSON("_id" << 1), updatePostImage);
    EXPECT_FALSE(clusteredDocumentFor(BSON("_id" << 2)).has_value());
    assertClusteredDocumentIs(BSON("_id" << 3), insertDoc);
}

DEATH_TEST_F(ClusteredPreparedTransactionValidationHashDeathTest,
             ClusteredPreparedTransactionUpdateMismatchedHashFasserts,
             "12851600") {
    const BSONObj preImage = BSON("_id" << 1 << "x" << 100);
    insertClusteredDocument(preImage);

    const BSONObj postImage = BSON("_id" << 1 << "x" << 200);
    std::ignore = runPreparedTransactionSteadyState(
        {makeClusteredInnerOp(_clusteredNss,
                              _clusteredUuid,
                              OpTypeEnum::kUpdate,
                              postImage,
                              BSON("_id" << 1),
                              corrupt(computeUpdateValidationHash(preImage, postImage)))});
}

DEATH_TEST_F(ClusteredPreparedTransactionValidationHashDeathTest,
             TimeseriesBucketPreparedTransactionInsertMismatchedHashFasserts,
             "12851600") {
    const BSONObj bucket = makeBucketDoc(OID::gen(), {10});
    std::ignore = runPreparedTransactionSteadyState(
        {makeClusteredInnerOp(_timeseriesNss,
                              _timeseriesUuid,
                              OpTypeEnum::kInsert,
                              bucket,
                              boost::none,
                              corrupt(computeDocValidationHash(bucket)))});
}

}  // namespace
}  // namespace repl
}  // namespace mongo
