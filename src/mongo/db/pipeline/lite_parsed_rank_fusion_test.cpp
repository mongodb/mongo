// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/pipeline/lite_parsed_rank_fusion.h"

#include "mongo/bson/bsonobj.h"
#include "mongo/bson/json.h"
#include "mongo/db/auth/action_type.h"
#include "mongo/db/auth/privilege.h"
#include "mongo/db/auth/resource_pattern.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/pipeline/aggregation_context_fixture.h"
#include "mongo/db/pipeline/document_source_rank_fusion.h"
#include "mongo/db/pipeline/expression_context.h"
#include "mongo/db/pipeline/lite_parsed_pipeline.h"
#include "mongo/db/pipeline/pipeline_factory.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"

namespace mongo {
namespace {

class LiteParsedRankFusionTest : public service_context_test::WithSetupTransportLayer,
                                 public AggregationContextFixture {
protected:
    std::unique_ptr<Pipeline> makePipelineFromStages(const std::vector<BSONObj>& pipeline) {
        return pipeline_factory::makePipeline(
            pipeline,
            getExpCtx(),
            pipeline_factory::MakePipelineOptions{.attachCursorSource = false});
    }

private:
    unittest::ServerParameterGuard featureFlagController1{"featureFlagRankFusionBasic", true};
    unittest::ServerParameterGuard featureFlagController2{"featureFlagRankFusionFull", true};
    unittest::ServerParameterGuard _ifrFlagController{"featureFlagExtensionsInsideHybridSearch",
                                                      true};
};

TEST_F(LiteParsedRankFusionTest, ErrorsIfNoInputsField) {
    std::vector<BSONObj> pipeline = {fromjson(R"({
        $rankFusion: {}
    })")};

    ASSERT_THROWS_CODE(
        makePipelineFromStages(pipeline), AssertionException, ErrorCodes::IDLFailedToParse);
}

TEST_F(LiteParsedRankFusionTest, ErrorsIfNoNestedObject) {
    std::vector<BSONObj> pipeline = {fromjson(R"({
        $rankFusion: "not_an_object"
    })")};

    ASSERT_THROWS_CODE(
        makePipelineFromStages(pipeline), AssertionException, ErrorCodes::FailedToParse);
}

TEST_F(LiteParsedRankFusionTest, ErrorsIfUnknownField) {
    std::vector<BSONObj> pipeline = {fromjson(R"({
        $rankFusion: {
            input: { pipelines: { p: [{ $match: { x: 1 } }, { $sort: { x: 1 } }] } },
            unknown: "bad field"
        }
    })")};

    ASSERT_THROWS_CODE(
        makePipelineFromStages(pipeline), AssertionException, ErrorCodes::IDLUnknownField);
}

TEST_F(LiteParsedRankFusionTest, ErrorsIfInputsIsNotObject) {
    std::vector<BSONObj> pipeline = {fromjson(R"({
        $rankFusion: {
            input: "not an object"
        }
    })")};

    ASSERT_THROWS_CODE(
        makePipelineFromStages(pipeline), AssertionException, ErrorCodes::TypeMismatch);
}

TEST_F(LiteParsedRankFusionTest, ErrorsIfPipelineNameEmpty) {
    auto spec = fromjson(R"({
        $rankFusion: {
            input: {
                pipelines: {
                    "": [
                        { $match: { author: "Agatha Christie" } },
                        { $sort: { author: 1 } }
                    ],
                    valid: [
                        { $sort: { x: 1 } }
                    ]
                }
            }
        }
    })");

    auto nss = getExpCtx()->getNamespaceString();
    auto liteParsed = LiteParsedRankFusion::parse(nss, spec.firstElement(), {});
    ASSERT_THROWS_CODE(
        liteParsed->validate(getExpCtx()->getOperationContext()), AssertionException, 15998);
}

TEST_F(LiteParsedRankFusionTest, ErrorsIfPipelineNameStartsWithDollar) {
    auto spec = fromjson(R"({
        $rankFusion: {
            input: {
                pipelines: {
                    $invalid: [
                        { $match: { author: "Agatha Christie" } },
                        { $sort: { author: 1 } }
                    ]
                }
            }
        }
    })");

    auto nss = getExpCtx()->getNamespaceString();
    auto liteParsed = LiteParsedRankFusion::parse(nss, spec.firstElement(), {});
    ASSERT_THROWS_CODE(
        liteParsed->validate(getExpCtx()->getOperationContext()), AssertionException, 16410);
}

TEST_F(LiteParsedRankFusionTest, ErrorsIfPipelineNameContainsDot) {
    auto spec = fromjson(R"({
        $rankFusion: {
            input: {
                pipelines: {
                    "invalid.name": [
                        { $match: { author: "Agatha Christie" } },
                        { $sort: { author: 1 } }
                    ]
                }
            }
        }
    })");

    auto nss = getExpCtx()->getNamespaceString();
    auto liteParsed = LiteParsedRankFusion::parse(nss, spec.firstElement(), {});
    ASSERT_THROWS_CODE(
        liteParsed->validate(getExpCtx()->getOperationContext()), AssertionException, 16412);
}

TEST_F(LiteParsedRankFusionTest, ValidateThrowsOnDuplicatePipelineNames) {
    // Construct BSON with duplicate pipeline names manually since fromjson deduplicates.
    auto spec =
        BSON("$rankFusion" << BSON(
                 "input" << BSON("pipelines" << BSON(
                                     "dup" << BSON_ARRAY(BSON("$sort" << BSON("x" << 1))) << "dup"
                                           << BSON_ARRAY(BSON("$sort" << BSON("y" << 1)))))));

    auto nss = getExpCtx()->getNamespaceString();
    auto liteParsed = LiteParsedRankFusion::parse(nss, spec.firstElement(), {});
    ASSERT_THROWS_CODE(
        liteParsed->validate(getExpCtx()->getOperationContext()), AssertionException, 12108714);
}

TEST_F(LiteParsedRankFusionTest, ErrorsIfRankFusionNotFirstStage) {
    auto nss = getExpCtx()->getNamespaceString();
    std::vector<BSONObj> pipeline = {BSON("$match" << BSON("x" << 1)), fromjson(R"({
            $rankFusion: {
                input: {
                    pipelines: {
                        p: [
                            { $match: { author: "Agatha Christie" } },
                            { $sort: { author: 1 } }
                        ]
                    }
                }
            }
        })")};

    LiteParsedPipeline lpp(nss, pipeline);
    ASSERT_THROWS_CODE(
        lpp.validate(getExpCtx()->getOperationContext(), false), AssertionException, 10170100);
}

TEST_F(LiteParsedRankFusionTest, ErrorsIfScoreDetailsWithoutRankFusionFullFF) {
    unittest::ServerParameterGuard rankFusionFullController{"featureFlagRankFusionFull", false};
    std::vector<BSONObj> pipeline = {fromjson(R"({
        $rankFusion: {
            input: {
                pipelines: {
                    agatha: [
                        { $match: { author: "Agatha Christie" } },
                        { $sort: { author: 1 } }
                    ]
                }
            },
            scoreDetails: true
        }
    })")};

    ASSERT_THROWS_CODE(
        makePipelineFromStages(pipeline), AssertionException, ErrorCodes::QueryFeatureNotAllowed);
}

TEST_F(LiteParsedRankFusionTest, SucceedsWithValidRankedSelectionPipeline) {
    getExpCtx()->setResolvedNamespaces(
        ResolvedNamespaceMap{{getExpCtx()->getNamespaceString(),
                              {getExpCtx()->getNamespaceString(), std::vector<BSONObj>()}}});

    std::vector<BSONObj> pipeline = {fromjson(R"({
        $rankFusion: {
            input: {
                pipelines: {
                    matchAuthor: [
                        { $match: { author: "Agatha Christie" } },
                        { $sort: { author: 1 } }
                    ]
                }
            }
        }
    })")};

    auto result = makePipelineFromStages(pipeline);
    ASSERT(result != nullptr);
    ASSERT_GT(result->getSources().size(), 0U);
}

TEST_F(LiteParsedRankFusionTest, ValidateSucceedsWithValidRankedPipeline) {
    auto spec = fromjson(R"({
        $rankFusion: {
            input: {
                pipelines: {
                    p1: [{$sort: {x: 1}}]
                }
            }
        }
    })");

    auto nss = getExpCtx()->getNamespaceString();
    auto liteParsed = LiteParsedRankFusion::parse(nss, spec.firstElement(), {});
    liteParsed->validate(getExpCtx()->getOperationContext());  // Should not throw.
}

TEST_F(LiteParsedRankFusionTest, ValidateThrowsOnEmptySubpipeline) {
    auto nss = getExpCtx()->getNamespaceString();
    auto spec =
        BSON("$rankFusion" << BSON("input" << BSON("pipelines" << BSON("p1" << BSONArray()))));
    auto liteParsed = LiteParsedRankFusion::parse(nss, spec.firstElement(), {});
    ASSERT_THROWS_CODE(
        liteParsed->validate(getExpCtx()->getOperationContext()), AssertionException, 12108700);
}

TEST_F(LiteParsedRankFusionTest, ValidateThrowsOnNonRankedPipeline) {
    auto spec = fromjson(R"({
        $rankFusion: {
            input: {
                pipelines: {
                    p1: [{$match: {x: 1}}]
                }
            }
        }
    })");

    auto nss = getExpCtx()->getNamespaceString();
    auto liteParsed = LiteParsedRankFusion::parse(nss, spec.firstElement(), {});
    ASSERT_THROWS_CODE(
        liteParsed->validate(getExpCtx()->getOperationContext()), AssertionException, 12108702);
}

TEST_F(LiteParsedRankFusionTest, ValidateThrowsOnNonSelectionStage) {
    auto spec = fromjson(R"({
        $rankFusion: {
            input: {
                pipelines: {
                    p1: [{$sort: {x: 1}}, {$addFields: {y: 1}}]
                }
            }
        }
    })");

    auto nss = getExpCtx()->getNamespaceString();
    auto liteParsed = LiteParsedRankFusion::parse(nss, spec.firstElement(), {});
    ASSERT_THROWS_CODE(
        liteParsed->validate(getExpCtx()->getOperationContext()), AssertionException, 12108704);
}

TEST_F(LiteParsedRankFusionTest, ValidateThrowsOnNestedHybridSearch) {
    auto spec = fromjson(R"({
        $rankFusion: {
            input: {
                pipelines: {
                    p1: [{$rankFusion: {input: {pipelines: {inner: [{$sort: {x: 1}}]}}}}]
                }
            }
        }
    })");

    auto nss = getExpCtx()->getNamespaceString();
    auto liteParsed = LiteParsedRankFusion::parse(nss, spec.firstElement(), {});
    ASSERT_THROWS_CODE(
        liteParsed->validate(getExpCtx()->getOperationContext()), AssertionException, 12108701);
}

TEST_F(LiteParsedRankFusionTest, ValidateThrowsOnScoreStageInPipeline) {
    auto spec = fromjson(R"({
        $rankFusion: {
            input: {
                pipelines: {
                    p1: [{$sort: {x: 1}}, {$score: {}}]
                }
            }
        }
    })");

    auto nss = getExpCtx()->getNamespaceString();
    auto liteParsed = LiteParsedRankFusion::parse(nss, spec.firstElement(), {});
    ASSERT_THROWS_CODE(
        liteParsed->validate(getExpCtx()->getOperationContext()), AssertionException, 12108703);
}

TEST_F(LiteParsedRankFusionTest, ValidateSucceedsWithMultipleValidPipelines) {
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
    auto liteParsed = LiteParsedRankFusion::parse(nss, spec.firstElement(), {});
    liteParsed->validate(getExpCtx()->getOperationContext());  // Should not throw.
}

TEST_F(LiteParsedRankFusionTest, IsSearchStageReflectsExecutedHeadNotBsonOrder) {
    // isSearchStage() gates whether view-on-view resolution skips prepending the view (relying on
    // $_internalSearchIdLookup instead). It must reflect the pipeline the desugarer executes as the
    // head -- the name-sorted-first one -- not the BSON-order-first one. Here the $search decoy is
    // written first in the BSON but sorts last ("zzz_..."); the $match head sorts first
    // ("aaa_..."). A BSON-order answer would report "search" and cause the view filter to be
    // skipped while the unfiltered $match head runs on the base collection.
    auto spec = fromjson(R"({
        $rankFusion: {
            input: {
                pipelines: {
                    zzz_search_decoy: [{$search: {index: "idx", text: {query: "a", path: "b"}}}],
                    aaa_leak_match: [{$match: {}}, {$sort: {_id: 1}}]
                }
            }
        }
    })");
    auto nss = getExpCtx()->getNamespaceString();
    auto liteParsed = LiteParsedRankFusion::parse(nss, spec.firstElement(), {});
    ASSERT_FALSE(liteParsed->isSearchStage());
}

TEST_F(LiteParsedRankFusionTest, IsSearchStageTrueWhenExecutedHeadIsSearch) {
    // Sanity check the other direction: when the name-sorted-first pipeline is the search one, the
    // head is a mongot pipeline and isSearchStage() must be true.
    auto spec = fromjson(R"({
        $rankFusion: {
            input: {
                pipelines: {
                    aaa_search: [{$search: {index: "idx", text: {query: "a", path: "b"}}}],
                    zzz_match: [{$match: {}}, {$sort: {_id: 1}}]
                }
            }
        }
    })");
    auto nss = getExpCtx()->getNamespaceString();
    auto liteParsed = LiteParsedRankFusion::parse(nss, spec.firstElement(), {});
    ASSERT_TRUE(liteParsed->isSearchStage());
}

TEST_F(LiteParsedRankFusionTest, RequiredPrivilegesRequireFindOnAggregationNamespace) {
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
    auto liteParsed = LiteParsedRankFusion::parse(nss, spec.firstElement(), {});
    auto privs = liteParsed->requiredPrivileges(/*isMongos=*/false,
                                                /*bypassDocumentValidation=*/false);
    ASSERT_EQ(privs.size(), 1u);
    ASSERT_EQ(privs.front().getResourcePattern(), ResourcePattern::forExactNamespace(nss));
    ASSERT_TRUE(privs.front().getActions().contains(ActionType::find));
}

TEST_F(LiteParsedRankFusionTest, PipelineStartingWithInitialSourceStillRequiresFind) {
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

TEST_F(LiteParsedRankFusionTest, FacetBranchWithHybridAfterInitialSourceStillRequiresFind) {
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
