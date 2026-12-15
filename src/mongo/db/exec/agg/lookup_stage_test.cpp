// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/exec/agg/lookup_stage.h"

#include "mongo/bson/json.h"
#include "mongo/bson/unordered_fields_bsonobj_comparator.h"
#include "mongo/db/database_name.h"
#include "mongo/db/exec/agg/document_source_to_stage_registry.h"
#include "mongo/db/exec/agg/mock_stage.h"
#include "mongo/db/exec/document_value/document_value_test_util.h"
#include "mongo/db/exec/document_value/value.h"
#include "mongo/db/pipeline/aggregation_context_fixture.h"
#include "mongo/db/pipeline/document_source_lookup_test_util.h"
#include "mongo/db/pipeline/document_source_union_with.h"
#include "mongo/db/pipeline/expression.h"
#include "mongo/db/pipeline/expression_context_builder.h"
#include "mongo/db/pipeline/pipeline_factory.h"
#include "mongo/db/query/allowed_contexts.h"
#include "mongo/db/topology/sharding_state.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/str.h"

#include <deque>
#include <limits>
#include <list>
#include <set>
#include <string_view>
#include <vector>

#include <boost/none.hpp>
#include <boost/optional/optional.hpp>
#include <boost/smart_ptr/intrusive_ptr.hpp>

namespace mongo {
namespace {
using namespace std::literals::string_view_literals;

using namespace test;

class LookupStageTest : public AggregationContextFixture {
protected:
    void setUp() override {
        AggregationContextFixture::setUp();
        ShardingState::create(getServiceContext());
        // By default, make a mock mongo interface without any results from the foreign collection.
        // Individual tests will make their own interface if they need mock results.
        getExpCtx()->setMongoProcessInterface(
            std::make_shared<DocumentSourceLookupMockMongoInterface>(
                std::deque<DocumentSource::GetNextResult>{}));
    }
};

const auto kExplain = query_shape::SerializationOptions{
    .verbosity = boost::make_optional(ExplainOptions::Verbosity::kQueryPlanner)};

TEST_F(LookupStageTest, ShouldPropagatePauses) {
    auto expCtx = getExpCtx();
    NamespaceString fromNs =
        NamespaceString::createNamespaceString_forTest(boost::none, "test", "foreign");
    expCtx->setResolvedNamespaces(ResolvedNamespaceMap{{fromNs, {fromNs, std::vector<BSONObj>()}}});

    // Mock the input of a foreign namespace, pausing every other result.
    auto mockLocalStage =
        exec::agg::MockStage::createForTest({Document{{"foreignId", 0}},
                                             DocumentSource::GetNextResult::makePauseExecution(),
                                             Document{{"foreignId", 1}},
                                             DocumentSource::GetNextResult::makePauseExecution()},
                                            expCtx);

    // Mock out the foreign collection.
    std::deque<DocumentSource::GetNextResult> mockForeignContents{Document{{"_id", 0}},
                                                                  Document{{"_id", 1}}};
    expCtx->setMongoProcessInterface(
        std::make_shared<DocumentSourceLookupMockMongoInterface>(std::move(mockForeignContents)));

    // Set up the $lookup stage.
    auto lookupSpec = Document{{"$lookup",
                                Document{{"from", fromNs.coll()},
                                         {"localField", "foreignId"sv},
                                         {"foreignField", "_id"sv},
                                         {"as", "foreignDocs"sv}}}}
                          .toBson();
    auto lookup = makeLookUpFromBson(lookupSpec.firstElement(), expCtx);
    auto lookupStage = exec::agg::buildStageAndStitch(lookup, mockLocalStage);

    auto next = lookupStage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_DOCUMENT_EQ(next.releaseDocument(),
                       (Document{{"foreignId", 0}, {"foreignDocs", {Document{{"_id", 0}}}}}));

    ASSERT_TRUE(lookupStage->getNext().isPaused());

    next = lookupStage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_DOCUMENT_EQ(next.releaseDocument(),
                       (Document{{"foreignId", 1}, {"foreignDocs", {Document{{"_id", 1}}}}}));

    ASSERT_TRUE(lookupStage->getNext().isPaused());

    ASSERT_TRUE(lookupStage->getNext().isEOF());
    ASSERT_TRUE(lookupStage->getNext().isEOF());
}

TEST_F(LookupStageTest, ShouldPropagatePausesWhileUnwinding) {
    auto expCtx = getExpCtx();
    NamespaceString fromNs =
        NamespaceString::createNamespaceString_forTest(boost::none, "test", "foreign");
    expCtx->setResolvedNamespaces(ResolvedNamespaceMap{{fromNs, {fromNs, std::vector<BSONObj>()}}});

    // Mock out the foreign collection.
    std::deque<DocumentSource::GetNextResult> mockForeignContents{Document{{"_id", 0}},
                                                                  Document{{"_id", 1}}};
    expCtx->setMongoProcessInterface(
        std::make_shared<DocumentSourceLookupMockMongoInterface>(std::move(mockForeignContents)));

    // Mock its input, pausing every other result.
    auto mockLocalStage =
        exec::agg::MockStage::createForTest({Document{{"foreignId", 0}},
                                             DocumentSource::GetNextResult::makePauseExecution(),
                                             Document{{"foreignId", 1}},
                                             DocumentSource::GetNextResult::makePauseExecution()},
                                            expCtx);

    // Set up the $lookup stage.
    auto lookupSpec = Document{{"$lookup",
                                Document{{"from", fromNs.coll()},
                                         {"localField", "foreignId"sv},
                                         {"foreignField", "_id"sv},
                                         {"as", "foreignDoc"sv}}}}
                          .toBson();
    auto lookup = makeLookUpFromBson(lookupSpec.firstElement(), expCtx);

    const bool preserveNullAndEmptyArrays = false;
    const boost::optional<std::string> includeArrayIndex = boost::none;
    lookup->setUnwindStage_forTest(DocumentSourceUnwind::create(
        expCtx, "foreignDoc", preserveNullAndEmptyArrays, includeArrayIndex));

    auto lookupStage = exec::agg::buildStageAndStitch(lookup.get(), mockLocalStage);

    auto next = lookupStage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_DOCUMENT_EQ(next.releaseDocument(),
                       (Document{{"foreignId", 0}, {"foreignDoc", Document{{"_id", 0}}}}));

    ASSERT_TRUE(lookupStage->getNext().isPaused());

    next = lookupStage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_DOCUMENT_EQ(next.releaseDocument(),
                       (Document{{"foreignId", 1}, {"foreignDoc", Document{{"_id", 1}}}}));

    ASSERT_TRUE(lookupStage->getNext().isPaused());

    ASSERT_TRUE(lookupStage->getNext().isEOF());
    ASSERT_TRUE(lookupStage->getNext().isEOF());
}

TEST_F(LookupStageTest, ShouldAccumulateForeignStatsOnceWhileUnwinding) {
    auto expCtx = getExpCtx();
    NamespaceString fromNs =
        NamespaceString::createNamespaceString_forTest(boost::none, "test", "foreign");
    expCtx->setResolvedNamespaces(ResolvedNamespaceMap{{fromNs, {fromNs, std::vector<BSONObj>()}}});
    expCtx->setMongoProcessInterface(std::make_shared<DocumentSourceLookupMockMongoInterface>(
        std::deque<DocumentSource::GetNextResult>{Document{{"_id", 0}}, Document{{"_id", 1}}}));

    auto mockLocalStage =
        exec::agg::MockStage::createForTest({Document{{"foreignId", 0}},
                                             DocumentSource::GetNextResult::makePauseExecution(),
                                             Document{{"foreignId", 1}},
                                             DocumentSource::GetNextResult::makePauseExecution()},
                                            expCtx);

    // Each foreign query sorts its one matching document, so the $lookup's 'keysSorted' counts
    // how many foreign queries' stats it has accumulated.
    auto lookup = makeLookUpFromJson(
        "{$lookup: {from: 'foreign', localField: 'foreignId', foreignField: '_id', "
        "pipeline: [{$sort: {_id: 1}}], as: 'foreignDoc'}}",
        expCtx);
    lookup->setUnwindStage_forTest(
        DocumentSourceUnwind::create(expCtx, "foreignDoc", false, boost::none));

    auto lookupStage = exec::agg::buildStageAndStitch(lookup.get(), mockLocalStage);
    auto keysSorted = [&] {
        return static_cast<const DocumentSourceLookupStats*>(lookupStage->getSpecificStats())
            ->planSummaryStats.keysSorted;
    };

    // A foreign query's stats are accumulated when the $lookup moves past its local document.
    ASSERT_TRUE(lookupStage->getNext().isAdvanced());
    ASSERT_EQ(keysSorted(), 0);
    ASSERT_TRUE(lookupStage->getNext().isPaused());
    ASSERT_EQ(keysSorted(), 1);
    ASSERT_TRUE(lookupStage->getNext().isAdvanced());
    ASSERT_EQ(keysSorted(), 1);
    ASSERT_TRUE(lookupStage->getNext().isPaused());
    ASSERT_EQ(keysSorted(), 2);

    ASSERT_TRUE(lookupStage->getNext().isEOF());
    ASSERT_TRUE(lookupStage->getNext().isEOF());
    ASSERT_EQ(keysSorted(), 2);

    lookupStage->dispose();
    ASSERT_EQ(keysSorted(), 2);
}

TEST_F(LookupStageTest, ShouldReplaceNonCorrelatedPrefixWithCacheAfterFirstSubPipelineIteration) {
    auto expCtx = getExpCtx();
    NamespaceString fromNs =
        NamespaceString::createNamespaceString_forTest(boost::none, "test", "coll");
    expCtx->setResolvedNamespaces(ResolvedNamespaceMap{{fromNs, {fromNs, std::vector<BSONObj>()}}});

    std::deque<DocumentSource::GetNextResult> mockForeignContents{
        Document{{"x", 0}}, Document{{"x", 1}}, Document{{"x", 2}}};
    expCtx->setMongoProcessInterface(
        std::make_shared<DocumentSourceLookupMockMongoInterface>(mockForeignContents));

    auto lookupDS = makeLookUpFromJson(
        "{$lookup: {let: {var1: '$_id'}, pipeline: [{$match: {x: {$gte: 0}}}, {$sort: {x: "
        "1}}, {$addFields: {varField: {$sum: ['$x', '$$var1']}}}], from: 'coll', as: "
        "'as'}}",
        expCtx);

    // Prepare the mocked local stage.
    auto mockLocalStage = exec::agg::MockStage::createForTest(
        {Document{{"_id", 0}}, Document{{"_id", 1}}, Document{{"_id", 2}}}, expCtx);

    auto lookupStage = buildLookUpStage(lookupDS);
    exec::agg::MockStage::setSource_forTest(lookupStage, mockLocalStage.get());

    // Confirm that the empty 'kBuilding' cache is placed just before the correlated $addFields.
    auto subPipeline =
        lookupStage->buildPipeline(lookupDS->getSubpipelineExpCtx(), DOC("_id" << 0));
    ASSERT(subPipeline);

    auto expectedPipe = fromjson(
        str::stream() << "[{$mock: {}}, {$match: {x: {$gte: 0}}}, {$sort: {sortKey: {x: 1}}}, "
                      << sequentialCacheStageObj(getExpCtx()->getOperationContext(), "kBuilding")
                      << ", {$addFields: {varField: {$sum: ['$x', {$const: 0}]}}}]");

    ASSERT_VALUE_EQ(Value(subPipeline->writeExplainOps(kExplain)), Value(BSONArray(expectedPipe)));

    // Verify the first result (non-cached) from the $lookup, for local document {_id: 0}.
    auto nonCachedResult = lookupStage->getNext();
    ASSERT(nonCachedResult.isAdvanced());
    ASSERT_DOCUMENT_EQ(
        Document{fromjson(
            "{_id: 0, as: [{x: 0, varField: 0}, {x: 1, varField: 1}, {x: 2, varField: 2}]}")},
        nonCachedResult.getDocument());

    // Preview the subpipeline that will be used to process the second local document {_id: 1}. The
    // sub-pipeline cache has been built on the first iteration, and is now serving in place of the
    // mocked foreign input source and the non-correlated stages at the start of the pipeline.
    subPipeline = lookupStage->buildPipeline(lookupDS->getSubpipelineExpCtx(), DOC("_id" << 1));
    ASSERT(subPipeline);

    expectedPipe = fromjson(
        str::stream() << "["
                      << sequentialCacheStageObj(getExpCtx()->getOperationContext(), "kServing")
                      << ", {$addFields: {varField: {$sum: ['$x', {$const: 1}]}}}]");

    ASSERT_VALUE_EQ(Value(subPipeline->writeExplainOps(kExplain)), Value(BSONArray(expectedPipe)));

    // Verify that the rest of the results are correctly constructed from the cache.
    auto cachedResult = lookupStage->getNext();
    ASSERT(cachedResult.isAdvanced());
    ASSERT_DOCUMENT_EQ(
        Document{fromjson(
            "{_id: 1, as: [{x: 0, varField: 1}, {x: 1, varField: 2}, {x: 2, varField: 3}]}")},
        cachedResult.getDocument());

    cachedResult = lookupStage->getNext();
    ASSERT(cachedResult.isAdvanced());
    ASSERT_DOCUMENT_EQ(
        Document{fromjson(
            "{_id: 2, as: [{x: 0, varField: 2}, {x: 1, varField: 3}, {x: 2, varField: 4}]}")},
        cachedResult.getDocument());
}

TEST_F(LookupStageTest, ShouldAbandonCacheIfMaxSizeIsExceededAfterFirstSubPipelineIteration) {
    auto expCtx = getExpCtx();
    NamespaceString fromNs =
        NamespaceString::createNamespaceString_forTest(boost::none, "test", "coll");
    expCtx->setResolvedNamespaces(ResolvedNamespaceMap{{fromNs, {fromNs, std::vector<BSONObj>()}}});

    std::deque<DocumentSource::GetNextResult> mockForeignContents{Document{{"x", 0}},
                                                                  Document{{"x", 1}}};
    expCtx->setMongoProcessInterface(
        std::make_shared<DocumentSourceLookupMockMongoInterface>(mockForeignContents));

    auto lookupDS = makeLookUpFromJson(
        "{$lookup: {let: {var1: '$_id'}, pipeline: [{$match: {x: {$gte: 0}}}, {$sort: {x: "
        "1}}, {$addFields: {varField: {$sum: ['$x', '$$var1']}}}], from: 'coll', as: "
        "'as'}}",
        expCtx);

    // Prepare the mocked local and foreign sources.
    auto mockLocalStage =
        exec::agg::MockStage::createForTest({Document{{"_id", 0}}, Document{{"_id", 1}}}, expCtx);

    auto lookupStage = buildLookUpStage(lookupDS);
    exec::agg::MockStage::setSource_forTest(lookupStage, mockLocalStage.get());

    // Ensure the cache is abandoned after the first iteration by setting its max size to 0.
    size_t maxCacheSizeBytes = 0;
    lookupStage->reInitializeCache_forTest(maxCacheSizeBytes);

    // Confirm that the empty 'kBuilding' cache is placed just before the correlated $addFields.
    auto subPipeline =
        lookupStage->buildPipeline(lookupDS->getSubpipelineExpCtx(), DOC("_id" << 0));
    ASSERT(subPipeline);

    auto expectedPipe = fromjson(
        str::stream() << "[{$mock: {}}, {$match: {x: {$gte: 0}}}, {$sort: {sortKey: {x: 1}}}, "
                      << sequentialCacheStageObj(
                             getExpCtx()->getOperationContext(), "kBuilding", 0ll)
                      << ", {$addFields: {varField: {$sum: ['$x', {$const: 0}]}}}]");

    ASSERT_VALUE_EQ(Value(subPipeline->writeExplainOps(kExplain)), Value(BSONArray(expectedPipe)));

    // Get the first result from the stage, for local document {_id: 0}.
    auto firstResult = lookupStage->getNext();
    ASSERT_DOCUMENT_EQ(
        Document{fromjson("{_id: 0, as: [{x: 0, varField: 0}, {x: 1, varField: 1}]}")},
        firstResult.getDocument());

    // Preview the subpipeline that will be used to process the second local document {_id: 1}. The
    // sub-pipeline cache exceeded its max size on the first iteration, was abandoned, and is now
    // absent from the pipeline.
    subPipeline = lookupStage->buildPipeline(lookupDS->getSubpipelineExpCtx(), DOC("_id" << 1));
    ASSERT(subPipeline);

    expectedPipe = fromjson(
        str::stream() << "[{$mock: {}}, {$match: {x: {$gte: 0}}}, {$sort: {sortKey: {x: 1}}}, "
                         "{$addFields: {varField: {$sum: ['$x', {$const: 1}]}}}]");

    ASSERT_VALUE_EQ(Value(subPipeline->writeExplainOps(kExplain)), Value(BSONArray(expectedPipe)));

    // Verify that the second document is constructed correctly without the cache.
    auto secondResult = lookupStage->getNext();

    ASSERT_DOCUMENT_EQ(
        Document{fromjson("{_id: 1, as: [{x: 0, varField: 1}, {x: 1, varField: 2}]}")},
        secondResult.getDocument());
}

TEST_F(LookupStageTest, AddingCacheStageWorksWithDisablePipelineRewrites) {
    // Disable pipeline rewrites.
    unittest::ServerParameterGuard controller("internalQueryMaxPipelineRewrites", 0);

    auto expCtx = getExpCtx();
    NamespaceString fromNs =
        NamespaceString::createNamespaceString_forTest(boost::none, "test", "coll");
    expCtx->setResolvedNamespaces(ResolvedNamespaceMap{{fromNs, {fromNs, std::vector<BSONObj>()}}});

    // Build lookup stage.
    constexpr auto json = R"(
    {
        $lookup: {
            from: "coll",
            let: {var1: "$_id"},
            pipeline: [
                {$match: {$expr: {$eq: ["$_id", "$$var1"]}}},
                {$project: {y: 1, computed: {$add: ["$y", 1]}}},
                {$sort: {y: 1}}
            ],
            as: "joined"
        }
    }
    )";
    auto lookupDS = makeLookUpFromJson(json, expCtx);
    auto lookupStage = buildLookUpStage(lookupDS);

    // Prepare the mocked local and foreign sources.
    std::deque<DocumentSource::GetNextResult> mockForeignContents{
        Document{{"_id", 1}, {"y", 10}},
        Document{{"_id", 2}, {"y", 20}},
        Document{{"_id", 3}, {"y", 30}},
    };

    expCtx->setMongoProcessInterface(
        std::make_shared<DocumentSourceLookupMockMongoInterface>(mockForeignContents));

    auto mockLocalStage = exec::agg::MockStage::createForTest({Document{{"_id", 1}, {"x", 1}},
                                                               Document{{"_id", 2}, {"x", 2}},
                                                               Document{{"_id", 3}, {"x", 3}}},
                                                              expCtx);

    exec::agg::MockStage::setSource_forTest(lookupStage, mockLocalStage.get());

    // buildPipeline adds the cache stage.
    auto subPipeline =
        lookupStage->buildPipeline(lookupDS->getSubpipelineExpCtx(), DOC("_id" << 1));
    ASSERT(subPipeline);
}

// Test-only expression, registered as $_testMemoryTrackerObserver, used as a $lookup 'let' value.
class MemoryTrackerObservingExpression final : public Expression {
public:
    static inline int gEvaluations = 0;
    static inline int gEvaluationsWithTracker = 0;
    static inline int64_t gLastTrackerMaxBytes = -1;
    static inline std::string_view gLastStageName;
    static void resetObservations() {
        gEvaluations = 0;
        gEvaluationsWithTracker = 0;
        gLastTrackerMaxBytes = -1;
        gLastStageName = std::string_view{};
    }

    explicit MemoryTrackerObservingExpression(ExpressionContext* expCtx) : Expression(expCtx) {}

    static boost::intrusive_ptr<Expression> parse(ExpressionContext* expCtx,
                                                  BSONElement expr,
                                                  const VariablesParseState&) {
        return make_intrusive<MemoryTrackerObservingExpression>(expCtx);
    }

    Value evaluate(const Document& root,
                   Variables* variables,
                   const EvaluationContext& ctx) const final {
        ++gEvaluations;
        if (ctx.tracker != nullptr) {
            ++gEvaluationsWithTracker;
            gLastTrackerMaxBytes = ctx.tracker->maxAllowedMemoryUsageBytes(
                getExpressionContext()->getOperationContext());
        }
        gLastStageName = ctx.stageName;
        return Value(1);
    }

    Value serialize(const query_shape::SerializationOptions& options = {}) const final {
        return Value(Document{});
    }
    boost::intrusive_ptr<Expression> clone(ExpressionContext& expCtx) const final {
        return make_intrusive<MemoryTrackerObservingExpression>(&expCtx);
    }
    void acceptVisitor(ExpressionMutableVisitor*) final {
        MONGO_UNREACHABLE;
    }
    void acceptVisitor(ExpressionConstVisitor*) const final {
        MONGO_UNREACHABLE;
    }
};

REGISTER_TEST_EXPRESSION(_testMemoryTrackerObserver,
                         MemoryTrackerObservingExpression::parse,
                         AllowedWithApiStrict::kAlways,
                         AllowedWithClientType::kAny,
                         nullptr /* featureFlag */);

struct LookupTestResult {
    boost::intrusive_ptr<exec::agg::Stage> stage;
    boost::intrusive_ptr<exec::agg::MockStage> source;  // must outlive stage
};

// Runs a $lookup over a single local document whose 'let' variable is the tracker-observing
// expression, resetting the observation counters first.
LookupTestResult runLookupWithObservingLetVariable(
    const boost::intrusive_ptr<ExpressionContext>& expCtx) {
    MemoryTrackerObservingExpression::resetObservations();

    NamespaceString fromNs =
        NamespaceString::createNamespaceString_forTest(boost::none, "test", "coll");
    expCtx->setResolvedNamespaces(ResolvedNamespaceMap{{fromNs, {fromNs, std::vector<BSONObj>()}}});
    expCtx->setMongoProcessInterface(std::make_shared<DocumentSourceLookupMockMongoInterface>(
        std::deque<DocumentSource::GetNextResult>{Document{{"x", 0}}}));

    auto lookupDS = makeLookUpFromJson(
        "{$lookup: {let: {var1: {$_testMemoryTrackerObserver: {}}}, pipeline: [{$match: {x: {$gte: "
        "0}}}], from: 'coll', as: 'as'}}",
        expCtx);
    auto mockLocalStage = exec::agg::MockStage::createForTest({Document{{"_id", 0}}}, expCtx);
    auto lookupStage = buildLookUpStage(lookupDS);
    exec::agg::MockStage::setSource_forTest(lookupStage, mockLocalStage.get());
    while (lookupStage->getNext().isAdvanced()) {
    }
    return {lookupStage, mockLocalStage};
}

TEST_F(LookupStageTest, ThreadsMemoryTrackerWhenEvaluatingLetVariables) {
    unittest::ServerParameterGuard queryMemTracking("featureFlagQueryMemoryTracking", true);
    unittest::ServerParameterGuard exprMemTracking("featureFlagExpressionMemoryTracking", true);

    runLookupWithObservingLetVariable(getExpCtx());

    ASSERT_EQ(MemoryTrackerObservingExpression::gEvaluations, 1);
    ASSERT_EQ(MemoryTrackerObservingExpression::gEvaluationsWithTracker, 1);
}

TEST_F(LookupStageTest, DoesNotThreadMemoryTrackerWhenExpressionMemoryTrackingDisabled) {
    unittest::ServerParameterGuard queryMemTracking("featureFlagQueryMemoryTracking", true);
    unittest::ServerParameterGuard exprMemTracking("featureFlagExpressionMemoryTracking", false);

    runLookupWithObservingLetVariable(getExpCtx());

    ASSERT_EQ(MemoryTrackerObservingExpression::gEvaluations, 1);
    ASSERT_EQ(MemoryTrackerObservingExpression::gEvaluationsWithTracker, 0);
}

TEST_F(LookupStageTest, MemoryTrackerHasNoPerStageLimit) {
    unittest::ServerParameterGuard queryMemTracking("featureFlagQueryMemoryTracking", true);
    unittest::ServerParameterGuard exprMemTracking("featureFlagExpressionMemoryTracking", true);

    runLookupWithObservingLetVariable(getExpCtx());

    ASSERT_EQ(MemoryTrackerObservingExpression::gEvaluationsWithTracker, 1);
    ASSERT_EQ(MemoryTrackerObservingExpression::gLastTrackerMaxBytes,
              std::numeric_limits<int64_t>::max());
}

TEST_F(LookupStageTest, StageNameIsSetInEvaluationContext) {
    unittest::ServerParameterGuard queryMemTracking("featureFlagQueryMemoryTracking", true);
    unittest::ServerParameterGuard exprMemTracking("featureFlagExpressionMemoryTracking", true);

    auto [stage, source] = runLookupWithObservingLetVariable(getExpCtx());

    ASSERT_EQ(MemoryTrackerObservingExpression::gLastStageName, "$lookup");
}

TEST_F(LookupStageTest, ExplainOutputIncludesExpressionEvaluationPeakMemoryBytesWhenEnabled) {
    unittest::ServerParameterGuard queryMemTracking("featureFlagQueryMemoryTracking", true);
    unittest::ServerParameterGuard exprMemTracking("featureFlagExpressionMemoryTracking", true);

    auto [stage, source] = runLookupWithObservingLetVariable(getExpCtx());

    auto explain = stage->getExplainOutput();
    ASSERT(!explain.getNestedField("expressionEvaluationPeakMemoryBytes").missing());
}

TEST_F(LookupStageTest, ExplainOutputOmitsExpressionEvaluationPeakMemoryBytesWhenDisabled) {
    unittest::ServerParameterGuard queryMemTracking("featureFlagQueryMemoryTracking", true);
    unittest::ServerParameterGuard exprMemTracking("featureFlagExpressionMemoryTracking", false);

    auto [stage, source] = runLookupWithObservingLetVariable(getExpCtx());

    auto explain = stage->getExplainOutput();
    ASSERT(explain.getNestedField("expressionEvaluationPeakMemoryBytes").missing());
}
// A hybrid search subpipeline ($rankFusion, multi-input) in a $lookup on a view desugars into
// $unionWith branches. Those branches must see the view's stages; if they scan the backing
// collection directly, the view's filter is silently dropped from the lookup results.
TEST_F(LookupStageTest, HybridSubpipelineOnViewStitchesViewIntoUnionWithBranches) {
    auto expCtx = getExpCtx();
    auto viewNss = NamespaceString::createNamespaceString_forTest("test", "view");
    auto backingNss = NamespaceString::createNamespaceString_forTest("test", "backing");
    ResolvedNamespaceViewOptions viewOpts;
    viewOpts.involvedNamespaceIsAView = true;
    ResolvedNamespaceMap nsMap;
    nsMap.emplace(viewNss,
                  ResolvedNamespace(viewNss,
                                    backingNss,
                                    std::vector<BSONObj>{BSON("$match" << BSON("a" << 1))},
                                    BSONObj{},
                                    viewOpts));
    expCtx->setResolvedNamespaces(std::move(nsMap));

    // Backing collection documents: {_id: 1, a: 2} fails the view's $match and must never appear
    // in the lookup output.
    std::deque<DocumentSource::GetNextResult> foreignDocs{Document{{"_id", 0}, {"a", 1}},
                                                          Document{{"_id", 1}, {"a", 2}},
                                                          Document{{"_id", 2}, {"a", 1}}};
    expCtx->setMongoProcessInterface(
        std::make_shared<DocumentSourceLookupMockMongoInterface>(std::move(foreignDocs)));

    const auto rankFusion =
        BSON("$rankFusion" << BSON(
                 "input" << BSON("pipelines"
                                 << BSON("p1" << BSON_ARRAY(BSON("$sort" << BSON("a" << 1))) << "p2"
                                              << BSON_ARRAY(BSON("$sort" << BSON("a" << -1)))))));
    const auto lookupSpec = BSON("$lookup" << BSON("from" << viewNss.coll() << "localField" << "k"
                                                          << "foreignField" << "a" << "as" << "r"
                                                          << "pipeline" << BSON_ARRAY(rankFusion)));
    auto lookup = makeLookUpFromBson(lookupSpec.firstElement(), expCtx);
    auto mockLocalStage = exec::agg::MockStage::createForTest({Document{{"k", 1}}}, expCtx);
    auto lookupStage = exec::agg::buildStageAndStitch(lookup, mockLocalStage);

    auto next = lookupStage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    const auto results = next.releaseDocument().getField("r").getArray();
    std::set<int> ids;
    for (const auto& doc : results) {
        ids.insert(doc.getDocument().toBson().getField("_id").numberInt());
    }
    ASSERT_EQUALS(ids, (std::set<int>{0, 2}));

    ASSERT_TRUE(lookupStage->getNext().isEOF());
}

// $unionWith can end up with a 'coll' that never entered the resolved-namespaces map (e.g. the
// backing collection of a view after a $lookup view kickback). Cloning such a stage must not
// require the namespace to be resolved.
TEST_F(LookupStageTest, CloneUnionWithOverUnresolvedNamespaceDoesNotAssert) {
    auto expCtx = getExpCtx();
    auto backingNss = NamespaceString::createNamespaceString_forTest("test", "backing");
    // Intentionally leave 'backingNss' out of the resolved-namespaces map.
    expCtx->setResolvedNamespaces(ResolvedNamespaceMap{});

    auto pipeline = pipeline_factory::makePipeline(
        std::vector<BSONObj>{BSON("$unionWith" << BSON("coll" << backingNss.coll()))},
        expCtx,
        pipeline_factory::kOptionsMinimal);

    auto cloned = pipeline->clone(expCtx);
    ASSERT_TRUE(cloned);
}

// Cloning a $unionWith over a view when the clone's expCtx has the view resolved must keep the
// sub-pipeline targeting the view's backing collection. When the view is missing from the map, the
// clone cannot re-resolve it, so it falls back to the view namespace instead of asserting; the
// post-kickback contexts that reach this path register the backing namespace before execution.
TEST_F(LookupStageTest, CloneUnionWithOverViewMissingFromMap) {
    auto expCtx = getExpCtx();
    auto viewNss = NamespaceString::createNamespaceString_forTest("test", "view");
    auto backingNss = NamespaceString::createNamespaceString_forTest("test", "backing");

    ResolvedNamespaceMap nsMap;
    nsMap.emplace(viewNss,
                  ResolvedNamespace::makeForView(
                      viewNss, backingNss, std::vector<BSONObj>{BSON("$skip" << 1)}));
    expCtx->setResolvedNamespaces(std::move(nsMap));

    auto pipeline = pipeline_factory::makePipeline(
        std::vector<BSONObj>{BSON("$unionWith" << BSON("coll" << viewNss.coll()))},
        expCtx,
        pipeline_factory::kOptionsMinimal);

    auto* original = dynamic_cast<DocumentSourceUnionWith*>(pipeline->getSources().front().get());
    ASSERT(original);
    ASSERT_EQ(original->getSubpipelineExpCtx()->getNamespaceString(), backingNss);

    // Simulate a clone whose expCtx never saw the view.
    expCtx->setResolvedNamespaces(ResolvedNamespaceMap{});
    auto cloned = pipeline->clone(expCtx);

    auto* clonedUnion = dynamic_cast<DocumentSourceUnionWith*>(cloned->getSources().front().get());
    ASSERT(clonedUnion);
    // The view cannot be re-resolved during a clone, so the fallback keeps the view namespace
    // rather than asserting; execution-time registration covers the real paths that get here.
    ASSERT_EQ(clonedUnion->getSubpipelineExpCtx()->getNamespaceString(), viewNss);
}

// Counts every occurrence of a field name anywhere in a BSON tree, so a view stage applied twice is
// observable as two marker fields.
size_t countFieldOccurrences(const BSONObj& obj, std::string_view field) {
    size_t count = 0;
    for (const auto& el : obj) {
        if (el.fieldNameStringData() == field) {
            ++count;
        }
        if (el.isABSONObj()) {
            count += countFieldOccurrences(el.embeddedObject(), field);
        }
    }
    return count;
}

// A $lookup whose foreign namespace is a view re-parses its materialized subpipeline once per input
// document. This pins the binder's contract for the producers that actually run it (the FLE2
// rebuild re-parse), not the literal kickback, whose re-parse is handled by the legacy getView()
// branch. The nested $unionWith body already contains the inner view's stages, and the expCtx's
// user namespace is the backing collection rather than the view, so the binder must resolve the
// view from the stage's '_fromNs' to give the nested $unionWith the "already stitched" signal;
// without it the nested view would be applied twice.
TEST_F(LookupStageTest, AlreadyBoundReparseBindsNestedUnionWithViewOnce) {
    auto expCtx = getExpCtx();

    NamespaceString outerViewNs =
        NamespaceString::createNamespaceString_forTest(boost::none, "test", "outerView");
    NamespaceString innerViewNs =
        NamespaceString::createNamespaceString_forTest(boost::none, "test", "innerView");
    NamespaceString outerBackingNs =
        NamespaceString::createNamespaceString_forTest(boost::none, "test", "outerBacking");

    // The inner view's distinguishing stage. Applying it twice adds the marker field twice.
    const BSONObj innerViewStage = BSON("$set" << BSON("innerViewMarker" << 1));
    const std::vector<BSONObj> innerViewPipeline{innerViewStage};

    // The outer view's materialized pipeline, as a sharded-view kickback leaves it: the nested
    // $unionWith body already contains the inner view's stages.
    const std::vector<BSONObj> outerResolvedPipeline{
        BSON("$unionWith" << BSON("coll" << innerViewNs.coll() << "pipeline"
                                         << BSON_ARRAY(innerViewStage)))};

    expCtx->setResolvedNamespaces(ResolvedNamespaceMap{
        {outerViewNs, {outerViewNs, outerResolvedPipeline, boost::none, true}},
        {innerViewNs, {innerViewNs, innerViewPipeline, boost::none, true}},
    });

    // Reproduce the expCtx a sharded-view kickback leaves behind: the user namespace is the backing
    // collection, not the view. The binder must resolve the view from the stage's '_fromNs' rather
    // than from the expCtx's user namespace.
    auto fromExpCtx = makeCopyForSubPipelineFromExpressionContext(
        expCtx, outerBackingNs, boost::none, outerBackingNs);

    auto sharedState = std::make_shared<LookUpSharedState>();
    sharedState->resolvedPipeline = outerResolvedPipeline;
    sharedState->resolvedPipelineViewBinding = LookupResolvedPipelineViewBinding::kAlreadyBound;
    sharedState->viewBindingStart = 0;

    auto lookupStage = make_intrusive<exec::agg::LookUpStage>("$lookup"sv,
                                                              expCtx,
                                                              fromExpCtx,
                                                              outerViewNs,
                                                              /*fromNsIsAView=*/true,
                                                              FieldPath("out"),
                                                              boost::none,
                                                              boost::none,
                                                              boost::none,
                                                              std::vector<LetVariable>{},
                                                              fromExpCtx->variables,
                                                              fromExpCtx->variablesParseState,
                                                              /*hasUserPipeline=*/true,
                                                              /*hasAbsorbedUnwindSrc=*/false,
                                                              boost::none,
                                                              /*unwindPreserveNullsAndEmptyArrays=*/
                                                              false,
                                                              BSONObj(),
                                                              sharedState);

    auto builtPipeline = lookupStage->buildPipeline(fromExpCtx, DOC("_id" << 0));
    ASSERT(builtPipeline);

    const DocumentSource* unionWith = nullptr;
    for (const auto& src : builtPipeline->getSources()) {
        if (src->getSourceName() == "$unionWith"sv) {
            unionWith = src.get();
            break;
        }
    }
    ASSERT(unionWith);
    const auto* unionWithSubPipeline = unionWith->getSubPipeline();
    ASSERT(unionWithSubPipeline);

    size_t markerCount = 0;
    for (const auto& src : *unionWithSubPipeline) {
        markerCount +=
            countFieldOccurrences(src->serialize().getDocument().toBson(), "innerViewMarker");
    }
    ASSERT_EQ(markerCount, 1u);
}

class LookupStageTestDeathTest : public LookupStageTest {};

DEATH_TEST_F(LookupStageTestDeathTest, AlreadyBoundReparseStaleViewBindingStartFails, "13637000") {
    auto expCtx = getExpCtx();

    NamespaceString outerViewNs =
        NamespaceString::createNamespaceString_forTest(boost::none, "test", "outerView");
    NamespaceString innerViewNs =
        NamespaceString::createNamespaceString_forTest(boost::none, "test", "innerView");
    NamespaceString outerBackingNs =
        NamespaceString::createNamespaceString_forTest(boost::none, "test", "outerBacking");

    const BSONObj innerViewStage = BSON("$set" << BSON("innerViewMarker" << 1));
    const std::vector<BSONObj> innerViewPipeline{innerViewStage};

    const std::vector<BSONObj> outerResolvedPipeline{
        BSON("$unionWith" << BSON("coll" << innerViewNs.coll() << "pipeline"
                                         << BSON_ARRAY(innerViewStage)))};

    expCtx->setResolvedNamespaces(ResolvedNamespaceMap{
        {outerViewNs, {outerViewNs, outerResolvedPipeline, boost::none, true}},
        {innerViewNs, {innerViewNs, innerViewPipeline, boost::none, true}},
    });

    auto fromExpCtx = makeCopyForSubPipelineFromExpressionContext(
        expCtx, outerBackingNs, boost::none, outerBackingNs);

    auto sharedState = std::make_shared<LookUpSharedState>();
    sharedState->resolvedPipeline = outerResolvedPipeline;
    sharedState->resolvedPipelineViewBinding = LookupResolvedPipelineViewBinding::kAlreadyBound;
    // A single-stage pipeline, with a stale bound from a drifted kickback shift.
    sharedState->viewBindingStart = 5;

    auto lookupStage = make_intrusive<exec::agg::LookUpStage>("$lookup"sv,
                                                              expCtx,
                                                              fromExpCtx,
                                                              outerViewNs,
                                                              /*fromNsIsAView=*/true,
                                                              FieldPath("out"),
                                                              boost::none,
                                                              boost::none,
                                                              boost::none,
                                                              std::vector<LetVariable>{},
                                                              fromExpCtx->variables,
                                                              fromExpCtx->variablesParseState,
                                                              /*hasUserPipeline=*/true,
                                                              /*hasAbsorbedUnwindSrc=*/false,
                                                              boost::none,
                                                              /*unwindPreserveNullsAndEmptyArrays=*/
                                                              false,
                                                              BSONObj(),
                                                              sharedState);

    auto builtPipeline = lookupStage->buildPipeline(fromExpCtx, DOC("_id" << 0));
    ASSERT(builtPipeline);
}
}  // namespace
}  // namespace mongo
