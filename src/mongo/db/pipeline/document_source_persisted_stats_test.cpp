// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/pipeline/document_source_persisted_stats.h"

#include "mongo/db/exec/agg/document_source_to_stage_registry.h"
#include "mongo/db/exec/matcher/matcher.h"
#include "mongo/db/pipeline/aggregation_context_fixture.h"
#include "mongo/db/server_options.h"
#include "mongo/unittest/server_parameter_guard.h"

namespace mongo {

static const query_shape::SerializationOptions kExplain = query_shape::SerializationOptions{
    .verbosity = boost::make_optional(ExplainOptions::Verbosity::kQueryPlanner)};

class DocumentSourcePersistedStatsTest : public AggregationContextFixture {
public:
    boost::intrusive_ptr<DocumentSource> parse(const char* json) {
        return DocumentSourcePersistedStats::createFromBson(fromjson(json).firstElement(),
                                                            getExpCtx());
    }
};

TEST_F(DocumentSourcePersistedStatsTest, CanParseSamples) {
    ASSERT_DOES_NOT_THROW(parse("{$persistedStats: {statType: 'samples'}}"));
}

TEST_F(DocumentSourcePersistedStatsTest, CanParseFieldStats) {
    ASSERT_DOES_NOT_THROW(parse("{$persistedStats: {statType: 'fieldStats'}}"));
}

TEST_F(DocumentSourcePersistedStatsTest, ParserRejectsInvalid) {
    ASSERT_THROWS_CODE(
        parse("{$persistedStats: ''}"), AssertionException, ErrorCodes::FailedToParse);
    // these come from IDL which does not guarantee a specific code
    ASSERT_THROWS(parse("{$persistedStats: {statType: 'bogus'}}"), AssertionException);
    ASSERT_THROWS(parse("{$persistedStats: {statType: 'samples', extra: 1}}"), AssertionException);
    ASSERT_THROWS(parse("{$persistedStats: {statType: 'samples', targetedShard: 1}}"),
                  AssertionException);
}

TEST_F(DocumentSourcePersistedStatsTest, OptimizerAbsorbsFollowingMatch) {
    auto stage = parse("{$persistedStats: {statType: 'samples'}}");
    auto match = DocumentSourceMatch::create(fromjson("{pageNo: 0}"), getExpCtx());
    auto pipeline = Pipeline::create({stage, match}, getExpCtx());
    ASSERT_EQ(pipeline->size(), 2u);

    pipeline_optimization::optimizePipeline(*pipeline);
    ASSERT_EQ(pipeline->size(), 1u);
}

TEST_F(DocumentSourcePersistedStatsTest, SerializesAbsorbedMatchAsSeparateStage) {
    auto stage = parse("{$persistedStats: {statType: 'samples'}}");
    auto match = DocumentSourceMatch::create(fromjson("{pageNo: 0}"), getExpCtx());
    auto pipeline = Pipeline::create({stage, match}, getExpCtx());
    pipeline_optimization::optimizePipeline(*pipeline);

    auto serialized = pipeline->serialize();
    // when serializing normally, should separate the stages
    ASSERT_EQ(serialized.size(), 2u);
    ASSERT_BSONOBJ_EQ(serialized[0].getDocument().toBson(),
                      fromjson("{$persistedStats: {statType: 'samples'}}"));
    ASSERT_BSONOBJ_EQ(serialized[1].getDocument().toBson(), fromjson("{$match: {pageNo: 0}}"));
}

TEST_F(DocumentSourcePersistedStatsTest, ExplainFoldsAbsorbedMatchIntoStage) {
    auto stage = parse("{$persistedStats: {statType: 'samples'}}");
    auto match = DocumentSourceMatch::create(fromjson("{pageNo: 0}"), getExpCtx());
    auto pipeline = Pipeline::create({stage, match}, getExpCtx());
    pipeline_optimization::optimizePipeline(*pipeline);

    auto serialized = pipeline->writeExplainOps(kExplain);
    // when serializing for explain, should show the pushdown
    ASSERT_EQ(serialized.size(), 1u);
    ASSERT_BSONOBJ_EQ(serialized[0].getDocument().toBson(),
                      fromjson("{$persistedStats: {statType: 'samples', match: {pageNo: 0}}}"));
}

TEST_F(DocumentSourcePersistedStatsTest, LiteParsedValidateAcceptsWhenFeatureFlagEnabled) {
    // (Generic FCV reference): Set FCV so feature flag checks don't tassert on uninitialized FCV.
    serverGlobalParams.mutableFCV.setVersion(multiversion::GenericFCV::kLatest);
    unittest::ServerParameterGuard flag("featureFlagPersistentStats", true);
    auto lp = DocumentSourcePersistedStats::LiteParsed::parse(
        NamespaceString::createNamespaceString_forTest("test", "coll"),
        fromjson("{$persistedStats: {statType: 'samples'}}").firstElement(),
        LiteParserOptions{});
    ASSERT_DOES_NOT_THROW(lp->validate(getOpCtx()));
}

TEST_F(DocumentSourcePersistedStatsTest, LiteParsedValidateRejectsWhenFeatureFlagDisabled) {
    // (Generic FCV reference): Set FCV so feature flag checks don't tassert on uninitialized FCV.
    serverGlobalParams.mutableFCV.setVersion(multiversion::GenericFCV::kLatest);
    unittest::ServerParameterGuard flag("featureFlagPersistentStats", false);
    auto lp = DocumentSourcePersistedStats::LiteParsed::parse(
        NamespaceString::createNamespaceString_forTest("test", "coll"),
        fromjson("{$persistedStats: {statType: 'samples'}}").firstElement(),
        LiteParserOptions{});
    ASSERT_THROWS_CODE(lp->validate(getOpCtx()), DBException, ErrorCodes::QueryFeatureNotAllowed);
}

TEST_F(DocumentSourcePersistedStatsTest, OptimizerAbsorbsAllFiltersThatFollow) {
    auto pipeline = Pipeline::create({parse("{$persistedStats: {statType: 'samples'}}"),

                                      DocumentSourceMatch::create(fromjson("{a: 1}"), getExpCtx()),
                                      DocumentSourceMatch::create(fromjson("{b: 1}"), getExpCtx()),
                                      DocumentSourceMatch::create(fromjson("{c: 1}"), getExpCtx())},
                                     getExpCtx());
    pipeline_optimization::optimizePipeline(*pipeline);

    auto explain = pipeline->writeExplainOps(kExplain);
    ASSERT_EQ(explain.size(), 1u);
    auto filter = DocumentSourceMatch::create(
        explain[0].getDocument().toBson().getObjectField("$persistedStats").getObjectField("match"),
        getExpCtx());
    ASSERT_TRUE(
        exec::matcher::matchesBSON(filter->getMatchExpression(), fromjson("{a: 1, b: 1, c: 1}")));
    ASSERT_FALSE(
        exec::matcher::matchesBSON(filter->getMatchExpression(), fromjson("{a: 1, b: 1, c: 0}")));
}

class PersistedStatsMongoProcessInterface final : public StubMongoProcessInterface {
public:
    std::string getShardName(OperationContext*) const override {
        return "testShardName";
    }
};

TEST_F(DocumentSourcePersistedStatsTest, TargetedShardMismatchReturnsEOF) {
    getExpCtx()->setMongoProcessInterface(std::make_shared<PersistedStatsMongoProcessInterface>());
    auto stage = exec::agg::buildStage(
        parse("{$persistedStats: {statType: 'samples', targetedShard: 'otherShard'}}"));
    ASSERT(stage->getNext().isEOF());
}

}  // namespace mongo
