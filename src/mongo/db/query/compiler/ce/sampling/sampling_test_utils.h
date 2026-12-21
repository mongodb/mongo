// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/bson/bsonobj.h"
#include "mongo/db/collection_crud/collection_write_path.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/pipeline/expression_context_builder.h"
#include "mongo/db/query/compiler/ce/ce_test_utils.h"
#include "mongo/db/query/compiler/ce/persistence/psame_queue.h"
#include "mongo/db/query/compiler/ce/persistence/psame_task.h"
#include "mongo/db/query/compiler/ce/sampling/persistent_sample_loader.h"
#include "mongo/db/query/compiler/ce/sampling/sample.h"
#include "mongo/db/query/compiler/ce/sampling/sample_spec.h"
#include "mongo/db/query/compiler/ce/sampling/sampling_estimator_impl.h"
#include "mongo/db/query/compiler/physical_model/index_bounds/index_bounds.h"
#include "mongo/db/query/compiler/stats/value_utils.h"
#include "mongo/db/query/psame_parameters_gen.h"
#include "mongo/db/repl/oplog.h"
#include "mongo/db/server_options.h"
#include "mongo/db/shard_role/shard_catalog/catalog_raii.h"
#include "mongo/db/shard_role/shard_catalog/catalog_test_fixture.h"
#include "mongo/db/shard_role/shard_role.h"
#include "mongo/db/storage/write_unit_of_work.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/modules.h"
#include "mongo/util/uuid.h"

namespace mongo::ce {

class SamplingEstimatorForTesting : public SamplingEstimatorImpl {
public:
    using SamplingEstimatorImpl::SamplingEstimatorImpl;

    const std::vector<BSONObj>& getSample() {
        return _sample->docs();
    }

    /**
     * Directly sets the sample data, bypassing query execution. This allows tests to inject
     * specific samples (including duplicate documents that simulate sampling with replacement)
     * without needing a real collection.
     */
    void setSampleForTesting(std::vector<BSONObj> sample,
                             bool wasPersisted = false,
                             boost::optional<SamplingTechniqueEnum> technique = boost::none) {
        // Keep whatever technique the sample already carries unless the caller names one. Before
        // any sample is set, default to kRandom.
        const SamplingTechniqueEnum sampleTechnique = technique.value_or(
            _sample.has_value() ? _sample->technique() : SamplingTechniqueEnum::kRandom);
        _sample = wasPersisted ? Sample::makePersisted(std::move(sample),
                                                       sampleTechnique,
                                                       Date_t::now(),
                                                       /*numPagesInFullSample=*/1)
                               : Sample::makeOnTheFly(std::move(sample),
                                                      sampleTechnique,
                                                      /*numChunks=*/boost::none,
                                                      _spec.topLevelSampleFieldNames);
    }

    static bool matches(const OrderedIntervalList& oil, BSONElement val) {
        return matchesInterval(oil, oil.computeDirection(), val);
    }

    // Help function to compute the margin of error for the given sample size. The z parameter
    // corresponds to the confidence %.
    double marginOfError(double z) {
        return z * sqrt(0.25 / getSampleSize());
    }

    // Help function to compute confidence interval for a cardinality value. The z parameter
    // corresponds to the confidence %. Default value of z is for 95% confidence.
    std::pair<CardinalityEstimate, CardinalityEstimate> confidenceInterval(double card,
                                                                           double z = 1.96) {
        auto moe = marginOfError(z);
        double collCard = getCollCard().toDouble();

        double minCard = std::max(card - moe * collCard, 0.0);
        // maxCard could be greater than collCard if we're estimating the index keys scanned.
        double maxCard = card + moe * collCard;

        CardinalityEstimate expectedEstimateMin(mongo::cost_based_ranker::CardinalityType{minCard},
                                                mongo::cost_based_ranker::EstimationSource::Code);
        CardinalityEstimate expectedEstimateMax(mongo::cost_based_ranker::CardinalityType{maxCard},
                                                mongo::cost_based_ranker::EstimationSource::Code);
        return std::make_pair(expectedEstimateMin, expectedEstimateMax);
    }

    bool assertEstimateInConfidenceInterval(CardinalityEstimate estimate, double expectedCard) {
        auto expectedInterval = confidenceInterval(expectedCard);
        bool estimateInInterval =
            (cost_based_ranker::approxGtEq(estimate, expectedInterval.first) &&
             cost_based_ranker::approxLtEq(estimate, expectedInterval.second));
        if (!estimateInInterval) {
            // This is a functionality test. Print the error in case the estimate is outside of the
            // confidence interval.
            double error = abs(estimate.toDouble() - expectedCard) / getCollCard().toDouble();
            std::cout << "=== " << estimate.toString() << ", Interval = ("
                      << expectedInterval.first.toDouble() << ", "
                      << expectedInterval.second.toDouble() << "), Error " << error * 100 << "%"
                      << std::endl;
            return false;
        }
        return true;
    }
};

class SamplingEstimatorAssertingKeysScanned : public SamplingEstimatorForTesting {
public:
    using SamplingEstimatorForTesting::SamplingEstimatorForTesting;

    CardinalityEstimate estimateKeysScanned(const IndexBounds& bounds,
                                            const IndexEntry& indexEntry) const override {
        tassert(11068100, "This query should not invoke estimateKeysScanned", false);
        return SamplingEstimatorForTesting::estimateKeysScanned(bounds, indexEntry);
    }

    std::vector<CardinalityEstimate> estimateKeysScanned(
        const std::vector<const IndexBounds*>& bounds,
        const IndexEntry& indexEntry) const override {
        tassert(11068101, "This query should not invoke estimateKeysScanned", false);
        return SamplingEstimatorForTesting::estimateKeysScanned(bounds, indexEntry);
    }
};

class SamplingEstimatorTest : public CatalogTestFixture {
public:
    void setUp() override {
        _kTestNss = NamespaceString::createNamespaceString_forTest("TestDB", "TestColl");

        // (Generic FCV reference): Set FCV so feature flag checks don't tassert on undefined FCV.
        serverGlobalParams.mutableFCV.setVersion(multiversion::GenericFCV::kLatest);

        CatalogTestFixture::setUp();
        ASSERT_OK(storageInterface()->createCollection(
            operationContext(), _kTestNss, CollectionOptions()));
    }

    void tearDown() override {
        CatalogTestFixture::tearDown();
    }

    /**
     * Insert documents to the default collection.
     */
    void insertDocuments(const NamespaceString& nss,
                         std::vector<BSONObj> docs,
                         int batchSize = 50000);

    /**
     * Create a vector of "num" copies of pre-defined document.
     */
    std::vector<BSONObj> createDocuments(int num);

    void createIndex(const BSONObj& spec);

    /**
     * Generate a vector of BSONObj based on the input data.
     *
     * @param data is a vector of vector of values. The inner vectors represent the values for
     * each field (i.e., a column), and the outer vector represents a collection of fields.
     * @param fieldConfig The function combines of the provided values from "data" according the the
     * vector of field configurations, each field configuration represents a field. Specifically, it
     * extracts the field's name and position in the collection.
     *
     * The collection will contain as many fields as the maximum position of the user defined
     * fields in "fieldConfig". The remaining in-between fields are copies of the user defined
     * fields with names with suffix an underscore and a number. When defining the fields in the
     * collection, order the fields in increasing position order.
     */
    static std::vector<BSONObj> createDocumentsFromSBEValue(
        std::vector<std::vector<stats::SBEValue>> data,
        std::vector<CollectionFieldConfiguration> fieldConfig);

    static CardinalityEstimate makeCardinalityEstimate(
        double estimate,
        cost_based_ranker::EstimationSource source = cost_based_ranker::EstimationSource::Code) {
        return CardinalityEstimate(CardinalityType{estimate}, source);
    }

    void TestBody() override {}

    OperationContext* getOperationContext() const {
        return operationContext();
    }

    /**
     * Helper to create sampling estimator for unit tests. Inserts the default generated documents
     * into the default collection.
     */
    SamplingEstimatorForTesting createSamplingEstimatorForTesting(
        size_t collCard, size_t sampleSize, ce::ProjectionParams projectionParams);

    /**
     * Helper to create sampling estimator for unit tests. Inserts the caller-provided documents
     * into the default collection.
     */
    SamplingEstimatorForTesting createSamplingEstimatorForTesting(
        size_t collCard,
        size_t sampleSize,
        ce::ProjectionParams projectionParams,
        std::vector<BSONObj> docs);

    NamespaceString _kTestNss;
};

enum class SampleSizeDef { ErrorSetting1 = 1, ErrorSetting2 = 2, ErrorSetting5 = 3 };
enum class IndexCombinationTestSettings { kNone = 0, kSingleFieldIdx = 1, kAllIdxes = 2 };

struct PlanRankingExecutionStatistics {
    std::vector<double> multiplannerExecTimes;
    std::map<int, std::map<SampleSizeDef, std::vector<double>>> cbrExecTimes;
    std::map<SampleSizeDef, std::vector<double>> bareCQEvalExecTimes;
    std::map<SampleSizeDef, int> cbrSampleSizes;
    std::map<int, std::map<SampleSizeDef, std::vector<double>>> cbrGenerateSampleTimes;
    std::map<int, std::map<SampleSizeDef, std::vector<double>>> cbrPlanningTimes;
    std::vector<double> selectivities;
};

/**
 * Sets the confidence interval, margin of error, and sample size override knobs to the given values
 * and returns the sample size that the sampling estimator derives from them.
 */
size_t sampleSizeForKnobs(SamplingConfidenceIntervalEnum ci,
                          double marginOfError,
                          int sampleSizeOverride = 0);

/**
 * The size of the samples to persist under the current global knob values.
 */
size_t defaultPersistentSampleSize();

size_t translateSampleDefToActualSampleSize(SampleSizeDef sampleSizeDef);

std::pair<SamplingCEMethodEnum, boost::optional<int>> iniitalizeSamplingAlgoBasedOnChunks(
    int numOfChunks);

/**
 * Builds a planner-shaped IndexEntry for 'indexName' from the collection's index catalog via
 * indexEntryFromIndexCatalogEntry(), pinning the catalog entry (as the planner does) via
 * 'indexCatalogEntryStorage'.
 */
IndexEntry makeIndexEntry(OperationContext* opCtx,
                          const CollectionPtr& coll,
                          std::string indexName);

/**
 * Sampling accuracy test extension used as a vessel to generate samples over collections and
 * calculate the accuracy of cardinality estimation over those samples.
 * Each test instance represents a specific dataset (collection) configuration (size, data types)
 * and can run a variety of sample and query configurations
 */
class SamplingAccuracyTest : public CatalogTestFixture {
public:
    SamplingAccuracyTest() : CatalogTestFixture() {}

    void runSamplingEstimatorTestConfiguration(
        DataConfiguration dataConfig,
        WorkloadConfiguration queryConfig,
        std::vector<SampleSizeDef> sampleSizes,
        std::vector<std::pair<SamplingCEMethodEnum, boost::optional<int>>> samplingAlgoAndChunks,
        bool printResults = true);

    void runNDVSamplingEstimatorTestConfiguration(
        DataConfiguration dataConfig,
        WorkloadConfiguration queryConfig,
        int numIters,
        std::vector<SampleSizeDef> sampleSizes,
        std::vector<std::pair<SamplingCEMethodEnum, boost::optional<int>>> samplingAlgoAndChunks);
};

/**
 * Compare the set of fields the input workload configuration requires with the provided data
 * configuration. Returns true if all the fields required by the workload configuration appear in
 * the data configuration.
 */
bool dataConfigurationCoversQueryWorkload(DataConfiguration& dataConfig,
                                          WorkloadConfiguration& workloadConfig);

void initializeSamplingEstimator(DataConfiguration& configuration,
                                 SamplingEstimatorTest& samplingEstimatorTest);

/**
 * Create a collection with the given name and insert the given documents.
 * Persistent sample docs must be stored in a clustered collection indexed on _id, so clustered =
 * true must be passed when this helper is used to simulate the persisted samples collection.
 */
void createCollAndInsertDocuments(OperationContext* opCtx,
                                  const NamespaceString& nss,
                                  const std::vector<BSONObj>& docs,
                                  bool clustered = false);

/**
 * Given a MatchExpression and a vector of BSONObj, evaluate the MatchExpression against all the
 * BSONObjs and return the number of matching documents.
 * This function also takes an optional argument to limit the number of documents to evaluate, if it
 * is set, the function will only evaluate the 'limit' first documents from the vector.
 */
int evaluateMatchExpressionAgainstDataWithLimit(std::unique_ptr<MatchExpression> expr,
                                                const std::vector<BSONObj>& data,
                                                boost::optional<size_t> limit = boost::none);

/**
 * Given a set of fields that are candidates to be used to build indexes on, create a variety of
 * combinations of said fields defining single field and composite indexes. The second argument
 * "IndexCombinationTestSetting" defines the variety of combinations to create. 'kNone' will not
 * create any index, 'kSingleFieldIdx' will return only the single field indexes i.e., a vector of
 * vectors containing one object, 'kAllIndexes' will create all *in-sequence* combinations of the
 * set of given fields.
 */
std::vector<std::vector<std::string>> getIndexCombinations(
    const std::vector<std::string>& candidateIndexFields, IndexCombinationTestSettings setting);

std::string createIndexesAccordingToConfiguration(
    SamplingEstimatorTest& planRankingTest,
    std::vector<std::vector<std::string>>& indexCombinations);

std::unique_ptr<CanonicalQuery> createCanonicalQueryFromMatchExpression(
    SamplingEstimatorTest& planRankingTest, std::unique_ptr<MatchExpression> matchExpression);

ErrorCalculationSummary runQueries(WorkloadConfiguration queryConfig,
                                   std::vector<BSONObj>& bsonData,
                                   const SamplingEstimatorImpl* ceSample);

void printResult(DataConfiguration dataConfig,
                 int sampleSize,
                 WorkloadConfiguration queryConfig,
                 const std::pair<SamplingCEMethodEnum, boost::optional<int>>& samplingAlgoAndChunks,
                 ErrorCalculationSummary error);

/**
 * Helper function to create index bounds from generated query intervals.
 */
IndexBounds getIndexBounds(const QueryConfiguration& queryConfig,
                           std::vector<std::pair<stats::SBEValue, stats::SBEValue>>& intervals);


size_t numberKeysMatch(const IndexBounds& bounds,
                       const BSONObj& document,
                       bool skipDuplicateMatches = false);

/**
 * Build a v1 persistent-sample BSON doc for test inputs.
 *
 * `overrides` lets tests replace individual top-level fields of the built document — any field
 * present in `overrides` wins over the field this helper would have written. Use this for
 * malformed-doc cases (bad schema_version, non-array docs, wrong collection_uuid type, etc.).
 */
BSONObj buildPersistentSampleDoc(const UUID& collUuid,
                                 SamplingTechniqueEnum method,
                                 size_t requestedSampleSize,
                                 const std::vector<BSONObj>& docs,
                                 int schemaVersion = kPersistentSampleSchemaVersion,
                                 BSONObj overrides = BSONObj(),
                                 int pageNo = 0,
                                 size_t numDocsDiscarded = 0,
                                 uint64_t genId = kFirstPersistentSampleGenId,
                                 int numPages = 1);

/**
 * The fields of a single persistent sample page.
 */
struct PageParams {
    SamplingTechniqueEnum method = SamplingTechniqueEnum::kRandom;
    size_t requestedSampleSize = 384;
    uint64_t genId = kFirstPersistentSampleGenId;
    int pageNo = 0;
    int numPages = 1;
    size_t numDocsDiscarded = 0;
    std::vector<BSONObj> docs;
};

/**
 * Builds a single page document of a logical sample.
 */
BSONObj buildPage(const UUID& uuid, const PageParams& params = {});

/**
 * Builds a generation from `pages`.
 */
PersistentSampleGeneration generationOf(std::vector<BSONObj> pages);

/**
 * Build a BSON document of size `sizeBytes`, or at minimum the size of the BSON overhead of the
 * field names if `sizeBytes` is less than that.
 */
BSONObj makeSizedDoc(int id, size_t sizeBytes);

/**
 * Builds a SampleSpec for 'nss' that samples whole documents.
 */
SampleSpec makeSpec(const NamespaceString& nss,
                    size_t sampleSize,
                    SamplingCEMethodEnum method = SamplingCEMethodEnum::kRandom,
                    SamplingSourceEnum source = SamplingSourceEnum::kPersistentSample,
                    boost::optional<int> numChunks = boost::none);

/**
 * Acquires 'nss' for writing, as the sample loaders and SampleManager expect.
 */
CollectionOrViewAcquisition acquireCollectionForSampling(OperationContext* opCtx,
                                                         const NamespaceString& nss);

/**
 * Persists a single-page sample for 'nss' with docs {_id: 0, tag: "persisted"}, ..., {_id: numDocs
 * - 1, tag: "persisted"}. Any field in 'overrides' replaces the one built for the sample doc.
 */
void persistSampleForTest(OperationContext* opCtx,
                          const NamespaceString& nss,
                          SamplingTechniqueEnum method,
                          size_t requestedSampleSize,
                          int numDocs,
                          BSONObj overrides = BSONObj());

/**
 * Returns the integer `_id`s of 'docs', in order.
 */
std::vector<int> idsOf(const std::vector<BSONObj>& docs);

/**
 * Asserts that 'sample' holds the docs persisted by persistSampleForTest(), {_id: 0}, ...,
 * {_id: expectedSize - 1}, in order.
 */
void assertIsPersistedPrefix(const Sample& sample, size_t expectedSize);

/**
 * Returns 'numDocs' docs of about 1KB each.
 */
std::vector<BSONObj> makeMemoryLimitDocs(int numDocs);

/**
 * Enables PSAME while in scope.
 */
class ScopedEnablePSAME {
public:
    explicit ScopedEnablePSAME(bool automationEnabled = true);
    ~ScopedEnablePSAME();

    ScopedEnablePSAME(const ScopedEnablePSAME&) = delete;
    ScopedEnablePSAME& operator=(const ScopedEnablePSAME&) = delete;

private:
    unittest::ServerParameterGuard _psameFlag{"featureFlagPSAME", true};
    unittest::ServerParameterGuard _persistentStatsFlag{"featureFlagPersistentStats", true};
    const PSAMEConfiguration _previousConfiguration;
};

/**
 * A PSAME queue to set expectations on the tasks pushed to it.
 */
class MockPSAMEQueue : public PSAMEQueue {
public:
    MockPSAMEQueue() : PSAMEQueue(/*capacity=*/1) {}

    MOCK_METHOD(bool, tryPush, (std::unique_ptr<PSAMETask> task), (override));
};

/**
 * Matches a spec that requests persisting a random sample of 'requestedSampleSize' whole documents
 * of the collection 'nss' names, provided that collection still has the UUID 'expectedUuid'.
 */
testing::Matcher<const SampleSpec&> IsSamplePersistenceSpec(const NamespaceString& nss,
                                                            const UUID& expectedUuid,
                                                            size_t requestedSampleSize);

/**
 * Matches a FetchAndPersistSampleTask whose spec matches IsSamplePersistenceSpec(nss,
 * expectedUuid, requestedSampleSize).
 */
testing::Matcher<std::unique_ptr<PSAMETask>> IsSamplePersistenceRequest(const NamespaceString& nss,
                                                                        const UUID& expectedUuid,
                                                                        size_t requestedSampleSize);
}  // namespace mongo::ce
