/**
 *    Copyright (C) 2023-present MongoDB, Inc.
 *
 *    This program is free software: you can redistribute it and/or modify
 *    it under the terms of the Server Side Public License, version 1,
 *    as published by MongoDB, Inc.
 *
 *    This program is distributed in the hope that it will be useful,
 *    but WITHOUT ANY WARRANTY; without even the implied warranty of
 *    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *    Server Side Public License for more details.
 *
 *    You should have received a copy of the Server Side Public License
 *    along with this program. If not, see
 *    <http://www.mongodb.com/licensing/server-side-public-license>.
 *
 *    As a special exception, the copyright holders give permission to link the
 *    code of portions of this program with the OpenSSL library under certain
 *    conditions as described in each individual source file and distribute
 *    linked combinations including the program with the OpenSSL library. You
 *    must comply with the Server Side Public License in all respects for
 *    all of the code used other than as permitted herein. If you modify file(s)
 *    with this exception, you may extend this exception to your version of the
 *    file(s), but you are not obligated to do so. If you do not wish to do so,
 *    delete this exception statement from your version. If you delete this
 *    exception statement from all source files in the program, then also delete
 *    it in the license file.
 */
#include "mongo/db/pipeline/search/document_source_search.h"

#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/json.h"
#include "mongo/db/auth/action_type.h"
#include "mongo/db/auth/privilege.h"
#include "mongo/db/auth/resource_pattern.h"
#include "mongo/db/exec/document_value/document_value_test_util.h"
#include "mongo/db/exec/document_value/value.h"
#include "mongo/db/pipeline/aggregation_context_fixture.h"
#include "mongo/db/pipeline/expression_context_for_test.h"
#include "mongo/db/pipeline/search/document_source_internal_search_id_lookup.h"
#include "mongo/db/pipeline/search/document_source_internal_search_mongot_remote.h"
#include "mongo/db/pipeline/search/search_helper_bson_obj.h"
#include "mongo/db/query/search/mongot_options.h"
#include "mongo/transport/mock_session.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"

#include <boost/intrusive_ptr.hpp>

namespace mongo {

namespace {

using boost::intrusive_ptr;
using std::list;
using std::vector;

// One spec per internal-only field. Used by both the external-client rejection test and the
// internal-client acceptance test so the two stay in lock-step as fields are added.
static const std::vector<std::pair<std::string, std::string>> kInternalSearchFieldCases = {
    {"mongotQuery",
     R"({$search: {mongotQuery: {index: "default", text: {query: "hello", path: "body"}}}})"},
    {"mergingPipeline",
     R"({$search: {mergingPipeline: [{$lookup: {from: "secret", as: "leak", pipeline: []}}]}})"},
    {"metadataMergeProtocolVersion", R"({$search: {metadataMergeProtocolVersion: 1}})"},
    {"requiresSearchSequenceToken", R"({$search: {requiresSearchSequenceToken: true}})"},
    {"requiresSearchMetaCursor", R"({$search: {requiresSearchMetaCursor: true}})"},
    {"limit", R"({$search: {limit: 5}})"},
    {"sortSpec", R"({$search: {sortSpec: {score: -1}}})"},
    {"mongotDocsRequested", R"({$search: {mongotDocsRequested: 10}})"},
    {"docsNeededBounds",
     R"({$search: {docsNeededBounds: {minBounds: {type: "unknown"}, maxBounds: {type: "unknown"}}}})"},
};

class SearchTest : service_context_test::WithSetupTransportLayer,
                   public AggregationContextFixture {};

struct MockMongoInterface final : public StubMongoProcessInterface {
    bool inShardedEnvironment(OperationContext* opCtx) const override {
        return false;
    }
};

struct QueryExecutingMockMongoInterface final : public StubMongoProcessInterface {
    bool inShardedEnvironment(OperationContext* opCtx) const override {
        return false;
    }
    bool isExpectedToExecuteQueries() override {
        return true;
    }
};

TEST_F(SearchTest, ShouldSerializeAllNecessaryFieldsAtUnspecifiedVerbosity) {
    const auto mongotQuery = fromjson("{term: 'asdf'}");
    const auto stageObj = BSON("$search" << mongotQuery);

    auto expCtx = getExpCtx();
    expCtx->setMongoProcessInterface(std::make_unique<MockMongoInterface>());
    expCtx->setUUID(UUID::gen());

    intrusive_ptr<DocumentSource> searchDS =
        DocumentSourceSearch::createFromBson(stageObj.firstElement(), expCtx);
    list<intrusive_ptr<DocumentSource>> results =
        dynamic_cast<DocumentSourceSearch*>(searchDS.get())->desugar();
    ASSERT_EQUALS(results.size(), 2UL);

    const auto* mongotRemoteStage =
        dynamic_cast<DocumentSourceInternalSearchMongotRemote*>(results.front().get());
    ASSERT(mongotRemoteStage);

    const auto* idLookupStage =
        dynamic_cast<DocumentSourceInternalSearchIdLookUp*>(results.back().get());
    ASSERT(idLookupStage);

    vector<Value> explainedStages;
    mongotRemoteStage->serializeToArray(explainedStages);
    idLookupStage->serializeToArray(explainedStages);
    ASSERT_EQUALS(explainedStages.size(), 2UL);

    auto mongotRemoteExplain = explainedStages[0];
    ASSERT_DOCUMENT_EQ(mongotRemoteExplain.getDocument(),
                       Document({{"$_internalSearchMongotRemote", Document(mongotQuery)}}));

    auto idLookupExplain = explainedStages[1];
    ASSERT_DOCUMENT_EQ(idLookupExplain.getDocument(),
                       Document({{"$_internalSearchIdLookup", Document()}}));
}

TEST_F(SearchTest, ShouldFailToParseIfSpecIsNotObject) {
    const auto specObj = fromjson("{$search: 1}");
    ASSERT_THROWS_CODE(DocumentSourceSearch::createFromBson(specObj.firstElement(), getExpCtx()),
                       AssertionException,
                       ErrorCodes::FailedToParse);
}

TEST_F(SearchTest, IsMongotPipelineClassifiesRankFusionByExecutedHeadNotBsonOrder) {
    auto ifrContext = std::make_shared<IncrementalFeatureRolloutContext>(std::vector<BSONObj>{});
    auto pipeline = std::vector<BSONObj>{fromjson(R"({
        $rankFusion: {
            input: {
                pipelines: {
                    z_search_decoy: [{$search: {index: "idx", text: {query: "a", path: "b"}}}],
                    a_leak: [{$match: {}}, {$sort: {_id: 1}}]
                }
            }
        }
    })")};
    ASSERT_FALSE(search_helper_bson_obj::isMongotPipeline(ifrContext, pipeline));
}

TEST_F(SearchTest, IsMongotPipelineClassifiesRankFusionAsMongotWhenExecutedHeadIsSearch) {
    auto ifrContext = std::make_shared<IncrementalFeatureRolloutContext>(std::vector<BSONObj>{});
    auto pipeline = std::vector<BSONObj>{fromjson(R"({
        $rankFusion: {
            input: {
                pipelines: {
                    a_search: [{$search: {index: "idx", text: {query: "a", path: "b"}}}],
                    z_match: [{$match: {}}, {$sort: {_id: 1}}]
                }
            }
        }
    })")};
    ASSERT_TRUE(search_helper_bson_obj::isMongotPipeline(ifrContext, pipeline));
}

TEST_F(SearchTest, IsMongotPipelineClassifiesScoreFusionByExecutedHeadNotBsonOrder) {
    auto ifrContext = std::make_shared<IncrementalFeatureRolloutContext>(std::vector<BSONObj>{});
    auto pipeline = std::vector<BSONObj>{fromjson(R"({
        $scoreFusion: {
            input: {
                pipelines: {
                    z_search_decoy: [{$search: {index: "idx", text: {query: "a", path: "b"}}}],
                    a_leak: [{$match: {}}, {$score: {score: 1.0}}]
                },
                normalization: "none"
            }
        }
    })")};
    ASSERT_FALSE(search_helper_bson_obj::isMongotPipeline(ifrContext, pipeline));
}

// Each internal routing field must be individually rejected when supplied by an external client.
TEST_F(SearchTest, ExternalClientCannotSupplyInternalSearchFields) {
    // Bypass the mongot-host check so createFromBson reaches our internal-fields check.
    globalMongotParams.host = "localhost:27027";
    globalMongotParams.enabled = true;

    auto session = transport::MockSession::create(nullptr);
    auto externalClient = getServiceContext()->getService()->makeClient("externalClient", session);
    auto externalOpCtx = externalClient->makeOperationContext();

    auto expCtx = make_intrusive<ExpressionContextForTest>(externalOpCtx.get(),
                                                           getExpCtx()->getNamespaceString());
    expCtx->setMongoProcessInterface(std::make_unique<QueryExecutingMockMongoInterface>());

    for (const auto& [fieldName, spec] : kInternalSearchFieldCases) {
        const auto specBson = fromjson(spec);
        ASSERT_THROWS_CODE(DocumentSourceSearch::createFromBson(specBson.firstElement(), expCtx),
                           AssertionException,
                           5491300);
    }
}

// Internal clients (no transport session) must still be able to supply internal routing fields,
// since they are set by the router during sharded search planning.
TEST_F(SearchTest, InternalClientCanSupplyInternalSearchFields) {
    globalMongotParams.host = "localhost:27027";
    globalMongotParams.enabled = true;

    // The default test client has no transport session and is treated as internal.
    auto expCtx = getExpCtx();
    expCtx->setMongoProcessInterface(std::make_unique<QueryExecutingMockMongoInterface>());

    for (const auto& [fieldName, spec] : kInternalSearchFieldCases) {
        const auto specBson = fromjson(spec);
        ASSERT_DOES_NOT_THROW(
            DocumentSourceSearch::createFromBson(specBson.firstElement(), expCtx));
    }
}

TEST_F(SearchTest, SerializeAnonymizesMongotQueryForQueryStats) {
    const auto mongotQuery = fromjson("{index: 'default', text: {query: 'cakes', path: 'title'}}");
    const auto stageObj = BSON("$search" << mongotQuery);

    auto expCtx = getExpCtx();
    expCtx->setMongoProcessInterface(std::make_unique<MockMongoInterface>());

    intrusive_ptr<DocumentSource> searchDS =
        DocumentSourceSearch::createFromBson(stageObj.firstElement(), expCtx);

    const auto anonymized = Document({{"$search", Value(std::string{"?object"})}});

    // Query stats must collapse the whole query to a single anonymized object, regardless of
    // topology.
    expCtx->setInRouter(false);
    ASSERT_DOCUMENT_EQ(
        searchDS->serialize(SerializationOptions::kDebugQueryShapeSerializeOptions).getDocument(),
        anonymized);

    expCtx->setInRouter(true);
    ASSERT_DOCUMENT_EQ(
        searchDS->serialize(SerializationOptions::kDebugQueryShapeSerializeOptions).getDocument(),
        anonymized);
}

TEST_F(SearchTest, SerializeForExplainEmitsFullSpecOnlyOnRouter) {
    const auto mongotQuery = fromjson("{index: 'default', text: {query: 'cakes', path: 'title'}}");
    const auto stageObj = BSON("$search" << mongotQuery);

    auto expCtx = getExpCtx();
    expCtx->setMongoProcessInterface(std::make_unique<MockMongoInterface>());

    intrusive_ptr<DocumentSource> searchDS =
        DocumentSourceSearch::createFromBson(stageObj.firstElement(), expCtx);

    SerializationOptions opts;
    opts.verbosity = ExplainOptions::Verbosity::kQueryPlanner;

    // On a shard, explain only needs the mongotQuery, so the $search value is just the user query.
    expCtx->setInRouter(false);
    auto onShard = searchDS->serialize(opts);
    ASSERT_DOCUMENT_EQ(onShard.getDocument(), Document({{"$search", Document(mongotQuery)}}));

    // On a router, explain emits the full spec so the internal routing fields reach the shards.
    expCtx->setInRouter(true);
    auto onRouter = searchDS->serialize(opts);
    ASSERT_DOCUMENT_EQ(onRouter.getDocument(),
                       searchDS->serialize(SerializationOptions{}).getDocument());
    ASSERT_DOCUMENT_NE(onRouter.getDocument(), onShard.getDocument());
    ASSERT_DOCUMENT_EQ(onRouter.getDocument()
                           .getField("$search")
                           .getDocument()
                           .getField("mongotQuery")
                           .getDocument(),
                       Document(mongotQuery));
}

TEST_F(SearchTest, ScoreFusionRequiredPrivilegesRequireFindOnAggregationNamespace) {
    // $scoreFusion introduces its own read of the aggregation namespace (it desugars into
    // $unionWith stages targeting it), so like $unionWith/$lookup it must require "find" on that
    // namespace itself. Relying on the implicit "find" privilege is unsound because it is
    // suppressed when the pipeline begins with an initial source such as $indexStats.
    auto spec = fromjson(R"({
        $scoreFusion: {
            input: {
                pipelines: {
                    byX: [{$sort: {x: 1}}, {$score: {}}],
                    byY: [{$sort: {y: -1}}, {$score: {}}]
                },
                normalization: "none"
            }
        }
    })");

    auto nss = getExpCtx()->getNamespaceString();
    auto liteParsed = DocumentSourceScoreFusion::LiteParsed::parse(nss, spec.firstElement(), {});
    auto privs = liteParsed->requiredPrivileges(/*isMongos=*/false,
                                                /*bypassDocumentValidation=*/false);
    ASSERT_EQ(privs.size(), 1u);
    ASSERT_EQ(privs.front().getResourcePattern(), ResourcePattern::forExactNamespace(nss));
    ASSERT_TRUE(privs.front().getActions().contains(ActionType::find));
}

TEST_F(SearchTest, ScoreFusionPipelineStartingWithInitialSourceStillRequiresFind) {
    // Regression test for the privilege escalation where a pipeline beginning with an initial
    // source ($indexStats) suppresses the implicit "find" privilege on the namespace, leaving the
    // hybrid search stage's read of the collection unchecked.
    auto nss = getExpCtx()->getNamespaceString();
    std::vector<BSONObj> pipeline = {fromjson("{$indexStats: {}}"), fromjson(R"({
        $scoreFusion: {
            input: {
                pipelines: {
                    byX: [{$sort: {x: 1}}, {$score: {}}],
                    byY: [{$sort: {y: -1}}, {$score: {}}]
                },
                normalization: "none"
            }
        }
    })")};
    LiteParsedPipeline litePipeline(nss, pipeline, /*isRunningAgainstView_ForHybridSearch=*/true);
    auto privs = litePipeline.requiredPrivileges(/*isMongos=*/false,
                                                 /*bypassDocumentValidation=*/false);
    bool hasFind = false;
    bool hasIndexStats = false;
    for (const auto& priv : privs) {
        if (priv.getResourcePattern() == ResourcePattern::forExactNamespace(nss)) {
            hasFind |= priv.getActions().contains(ActionType::find);
            hasIndexStats |= priv.getActions().contains(ActionType::indexStats);
        }
    }
    ASSERT_TRUE(hasFind);
    ASSERT_TRUE(hasIndexStats);
}

TEST_F(SearchTest, FacetBranchWithScoreFusionAfterInitialSourceStillRequiresFind) {
    // A $scoreFusion nested in a $facet branch re-reads the aggregation namespace (its desugared
    // $unionWith inputs target it), so the "find" requirement must roll up through $facet even
    // when the outer pipeline begins with an initial source such as $indexStats.
    auto nss = getExpCtx()->getNamespaceString();
    std::vector<BSONObj> pipeline = {fromjson("{$indexStats: {}}"), fromjson(R"({
        $facet: {
            x: [{
                $scoreFusion: {
                    input: {
                        pipelines: {
                            byX: [{$sort: {x: 1}}, {$score: {}}],
                            byY: [{$sort: {y: -1}}, {$score: {}}]
                        },
                        normalization: "none"
                    }
                }
            }]
        }
    })")};
    LiteParsedPipeline litePipeline(nss, pipeline);
    auto privs = litePipeline.requiredPrivileges(/*isMongos=*/false,
                                                 /*bypassDocumentValidation=*/false);
    bool hasFind = false;
    bool hasIndexStats = false;
    for (const auto& priv : privs) {
        if (priv.getResourcePattern() == ResourcePattern::forExactNamespace(nss)) {
            hasFind |= priv.getActions().contains(ActionType::find);
            hasIndexStats |= priv.getActions().contains(ActionType::indexStats);
        }
    }
    ASSERT_TRUE(hasFind);
    ASSERT_TRUE(hasIndexStats);
}

TEST_F(SearchTest, RankFusionRequiredPrivilegesRequireFindOnAggregationNamespace) {
    // $rankFusion introduces its own read of the aggregation namespace (it desugars into
    // $unionWith stages targeting it), so like $unionWith/$lookup it must require "find" on that
    // namespace itself. Relying on the implicit "find" privilege is unsound because it is
    // suppressed when the pipeline begins with an initial source such as $indexStats.
    auto spec = fromjson(R"({
        $rankFusion: {
            input: {
                pipelines: {
                    byX: [{$sort: {x: 1}}],
                    byY: [{$sort: {y: -1}}]
                }
            }
        }
    })");

    auto nss = getExpCtx()->getNamespaceString();
    auto liteParsed = DocumentSourceRankFusion::LiteParsed::parse(nss, spec.firstElement(), {});
    auto privs = liteParsed->requiredPrivileges(/*isMongos=*/false,
                                                /*bypassDocumentValidation=*/false);
    ASSERT_EQ(privs.size(), 1u);
    ASSERT_EQ(privs.front().getResourcePattern(), ResourcePattern::forExactNamespace(nss));
    ASSERT_TRUE(privs.front().getActions().contains(ActionType::find));
}

TEST_F(SearchTest, RankFusionPipelineStartingWithInitialSourceStillRequiresFind) {
    // Regression test for the privilege escalation where a pipeline beginning with an initial
    // source ($indexStats) suppresses the implicit "find" privilege on the namespace, leaving the
    // hybrid search stage's read of the collection unchecked.
    auto nss = getExpCtx()->getNamespaceString();
    std::vector<BSONObj> pipeline = {fromjson("{$indexStats: {}}"), fromjson(R"({
        $rankFusion: {
            input: {
                pipelines: {
                    byX: [{$sort: {x: 1}}],
                    byY: [{$sort: {y: -1}}]
                }
            }
        }
    })")};
    LiteParsedPipeline litePipeline(nss, pipeline, /*isRunningAgainstView_ForHybridSearch=*/true);
    auto privs = litePipeline.requiredPrivileges(/*isMongos=*/false,
                                                 /*bypassDocumentValidation=*/false);
    bool hasFind = false;
    bool hasIndexStats = false;
    for (const auto& priv : privs) {
        if (priv.getResourcePattern() == ResourcePattern::forExactNamespace(nss)) {
            hasFind |= priv.getActions().contains(ActionType::find);
            hasIndexStats |= priv.getActions().contains(ActionType::indexStats);
        }
    }
    ASSERT_TRUE(hasFind);
    ASSERT_TRUE(hasIndexStats);
}

TEST_F(SearchTest, FacetBranchWithRankFusionAfterInitialSourceStillRequiresFind) {
    // A $rankFusion nested in a $facet branch re-reads the aggregation namespace (its desugared
    // $unionWith inputs target it), so the "find" requirement must roll up through $facet even
    // when the outer pipeline begins with an initial source such as $indexStats.
    auto nss = getExpCtx()->getNamespaceString();
    std::vector<BSONObj> pipeline = {fromjson("{$indexStats: {}}"), fromjson(R"({
        $facet: {
            x: [{
                $rankFusion: {
                    input: {
                        pipelines: {
                            byX: [{$sort: {x: 1}}],
                            byY: [{$sort: {y: -1}}]
                        }
                    }
                }
            }]
        }
    })")};
    LiteParsedPipeline litePipeline(nss, pipeline);
    auto privs = litePipeline.requiredPrivileges(/*isMongos=*/false,
                                                 /*bypassDocumentValidation=*/false);
    bool hasFind = false;
    bool hasIndexStats = false;
    for (const auto& priv : privs) {
        if (priv.getResourcePattern() == ResourcePattern::forExactNamespace(nss)) {
            hasFind |= priv.getActions().contains(ActionType::find);
            hasIndexStats |= priv.getActions().contains(ActionType::indexStats);
        }
    }
    ASSERT_TRUE(hasFind);
    ASSERT_TRUE(hasIndexStats);
}
}  // namespace
}  // namespace mongo
