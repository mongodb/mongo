// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/pipeline/lite_parsed_document_source.h"

#include "mongo/base/counter.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/db/commands/query_cmd/extension_metrics.h"
#include "mongo/db/feature_flag.h"
#include "mongo/db/incremental_feature_rollout.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/pipeline/lite_parsed_document_source_test_util.h"
#include "mongo/db/pipeline/lite_parsed_pipeline.h"
#include "mongo/db/pipeline/owned_lite_parsed_pipeline.h"
#include "mongo/db/pipeline/stage_params.h"
#include "mongo/db/pipeline/test_lite_parsed.h"
#include "mongo/db/query/allowed_contexts.h"
#include "mongo/db/query/query_feature_flags_gen.h"
#include "mongo/unittest/assert.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/framework.h"

namespace mongo {
using namespace std::literals::string_view_literals;
namespace {

const NamespaceString kTestNss =
    NamespaceString::createNamespaceString_forTest("test.liteParsedDocSource"sv);

DEFINE_LITE_PARSED_STAGE_DEFAULT_DERIVED(Mock);
ALLOCATE_STAGE_PARAMS_ID(mock, MockStageParams::id);

// Mock parser functions for testing
std::unique_ptr<LiteParsedDocumentSource> createMockParser(const NamespaceString& nss,
                                                           const BSONElement& spec,
                                                           const LiteParserOptions& options) {
    return std::make_unique<MockLiteParsed>(spec);
}

// Feature flag type that matches none of the supported kinds in setFallbackParser, to exercise
// the unrecognized-type guard.
class UnclassifiedMockFeatureFlag : public FeatureFlag {
public:
    bool allowRuntimeToggle() const override {
        return false;
    }

    void appendFlagValueAndMetadata(BSONObjBuilder& flagBuilder) const override {}

    bool checkWithContext(const VersionContext& vCtx,
                          IncrementalFeatureRolloutContext& ifrContext,
                          ServerGlobalParams::FCVSnapshot fcv) override {
        return false;
    }

    bool canBeEnabled() const override {
        return false;
    }

    bool getForServerParameter() const override {
        return false;
    }

    void setForServerParameter(bool enabled) override {}
};

}  // namespace

class LiteParserRegistrationTest : public unittest::Test {
protected:
    void setUp() override {
        primaryParser = {.parser = createMockParser,
                         .allowedWithApiStrict = AllowedWithApiStrict::kAlways,
                         .allowedWithClientType = AllowedWithClientType::kAny};
        fallbackParser = {.parser = createMockParser,
                          .allowedWithApiStrict = AllowedWithApiStrict::kNeverInVersion1,
                          .allowedWithClientType = AllowedWithClientType::kInternal};
    }

    void assertParserIsPrimary(const LiteParsedDocumentSource::LiteParserInfo& parserInfo) {
        ASSERT_EQ(parserInfo.allowedWithApiStrict, AllowedWithApiStrict::kAlways);
        ASSERT_EQ(parserInfo.allowedWithClientType, AllowedWithClientType::kAny);
    }

    void assertParserIsFallback(const LiteParsedDocumentSource::LiteParserInfo& parserInfo) {
        ASSERT_EQ(parserInfo.allowedWithApiStrict, AllowedWithApiStrict::kNeverInVersion1);
        ASSERT_EQ(parserInfo.allowedWithClientType, AllowedWithClientType::kInternal);
    }

    std::pair<LiteParsedDocumentSource::LiteParserRegistration, LiteParserOptions>
    makeRegistrationWithOptions(IncrementalRolloutFeatureFlag& mockFlag,
                                const boost::optional<bool> ifrFlagValue = boost::none) {
        LiteParsedDocumentSource::LiteParserRegistration registration;
        mockFlag.registerFlag();
        registration.setFallbackParser(std::move(fallbackParser), &mockFlag);
        registration.setPrimaryParser(std::move(primaryParser));
        LiteParserOptions options;
        if (ifrFlagValue) {
            std::vector<IFRFlagWireEntry> flagValues{
                IFRFlagWireEntry{mockFlag.getName(), *ifrFlagValue}};
            options.ifrContext = IncrementalFeatureRolloutContext::forTest(flagValues);
        }
        return {std::move(registration), std::move(options)};
    }

    LiteParsedDocumentSource::LiteParserInfo primaryParser;
    LiteParsedDocumentSource::LiteParserInfo fallbackParser;
};

TEST_F(LiteParserRegistrationTest, SetPrimaryParser) {
    LiteParsedDocumentSource::LiteParserRegistration registration;
    ASSERT_FALSE(registration.isPrimarySet());
    registration.setPrimaryParser(std::move(primaryParser));
    ASSERT_TRUE(registration.isPrimarySet());
}

TEST_F(LiteParserRegistrationTest, SetFallbackParser) {
    LiteParsedDocumentSource::LiteParserRegistration registration;

    // Create a mock IncrementalRolloutFeatureFlag.
    IncrementalRolloutFeatureFlag mockFlag("testFlag"sv, RolloutPhase::inDevelopment, false);
    registration.setFallbackParser(std::move(fallbackParser), &mockFlag);

    // Verify primary is still not set.
    ASSERT_FALSE(registration.isPrimarySet());
    ASSERT_TRUE(registration.isFallbackSet());
}

TEST_F(LiteParserRegistrationTest, GetParserWithoutFeatureFlag) {
    LiteParsedDocumentSource::LiteParserRegistration registration;

    registration.setPrimaryParser(std::move(primaryParser));

    // When there's no feature flag, should return primary parser.
    const auto& parserInfo = registration.getParserInfo();
    assertParserIsPrimary(parserInfo);
}

TEST_F(LiteParserRegistrationTest, GetParserWithFeatureFlagEnabled) {
    LiteParsedDocumentSource::LiteParserRegistration registration;

    IncrementalRolloutFeatureFlag mockFlag("testFlag"sv, RolloutPhase::inDevelopment, true);
    registration.setFallbackParser(std::move(fallbackParser), &mockFlag);
    registration.setPrimaryParser(std::move(primaryParser));

    // When feature flag is enabled, should return primary parser.
    const auto& parserInfo = registration.getParserInfo();
    assertParserIsPrimary(parserInfo);
}

TEST_F(LiteParserRegistrationTest, GetParserWithFeatureFlagDisabled) {
    LiteParsedDocumentSource::LiteParserRegistration registration;

    IncrementalRolloutFeatureFlag mockFlag("testFlag"sv, RolloutPhase::inDevelopment, false);
    registration.setFallbackParser(std::move(fallbackParser), &mockFlag);
    registration.setPrimaryParser(std::move(primaryParser));

    // When feature flag is disabled, should return fallback parser.
    const auto& parserInfo = registration.getParserInfo();
    assertParserIsFallback(parserInfo);
}

TEST_F(LiteParserRegistrationTest, GetParserWithChangingFeatureFlag) {
    LiteParsedDocumentSource::LiteParserRegistration registration;

    IncrementalRolloutFeatureFlag mockFlag("testFlag"sv, RolloutPhase::inDevelopment, false);
    registration.setFallbackParser(std::move(fallbackParser), &mockFlag);
    registration.setPrimaryParser(std::move(primaryParser));

    // When feature flag is disabled, should return fallback parser.
    assertParserIsFallback(registration.getParserInfo());

    // Enable the feature flag and check that the primary parser is chosen.
    mockFlag.setForServerParameter(true);
    assertParserIsPrimary(registration.getParserInfo());

    // Disable it and check that the fallback parser is chosen.
    mockFlag.setForServerParameter(false);
    assertParserIsFallback(registration.getParserInfo());
}

TEST_F(LiteParserRegistrationTest, GetParserWithIfrContextFlagEnabled) {
    static IncrementalRolloutFeatureFlag mockFlag(
        "testFlag1"sv, RolloutPhase::inDevelopment, false);
    const auto& [registration, options] = makeRegistrationWithOptions(mockFlag, true);

    // Should return primary parser because ifrContext overrides to enabled.
    const auto& parserInfo = registration.getParserInfo(options);
    assertParserIsPrimary(parserInfo);
}

TEST_F(LiteParserRegistrationTest, GetParserWithIfrContextFlagDisabled) {
    static IncrementalRolloutFeatureFlag mockFlag("testFlag2"sv, RolloutPhase::inDevelopment, true);
    const auto& [registration, options] = makeRegistrationWithOptions(mockFlag, false);

    // Should return fallback parser because ifrContext overrides to disabled.
    const auto& parserInfo = registration.getParserInfo(options);
    assertParserIsFallback(parserInfo);
}

TEST_F(LiteParserRegistrationTest, GetParserWithEmptyIfrContextFlag) {
    static IncrementalRolloutFeatureFlag mockFlag("testFlag3"sv, RolloutPhase::inDevelopment, true);
    const auto& [registration, options] = makeRegistrationWithOptions(mockFlag);

    // Should use checkEnabled() and return fallback parser.
    const auto& parserInfo = registration.getParserInfo(options);
    assertParserIsPrimary(parserInfo);
}

TEST_F(LiteParserRegistrationTest, GetParserWithBinaryCompatibleFlagIgnoresIfrContext) {
    LiteParsedDocumentSource::LiteParserRegistration registration;

    BinaryCompatibleFeatureFlag mockFlag(true);
    registration.setFallbackParser(std::move(fallbackParser), &mockFlag);
    registration.setPrimaryParser(std::move(primaryParser));

    LiteParserOptions options;
    options.ifrContext = IncrementalFeatureRolloutContext::forTest({});
    assertParserIsPrimary(registration.getParserInfo(options));
}

class LiteParsedDocumentSourceParseTest : public unittest::Test {
protected:
    void registerPrimaryParser() {
        ensureRegistration();
        LiteParsedDocumentSource::registerParser(
            _stageName,
            {.parser = createMockParser,
             .allowedWithApiStrict = AllowedWithApiStrict::kAlways,
             .allowedWithClientType = AllowedWithClientType::kAny});
    }

    void registerFallbackParser(FeatureFlag* ff) {
        ensureRegistration();
        LiteParsedDocumentSource::registerFallbackParser(
            _stageName,
            ff,
            {.parser = createMockParser,
             .allowedWithApiStrict = AllowedWithApiStrict::kNeverInVersion1,
             .allowedWithClientType = AllowedWithClientType::kInternal});
    }

    const LiteParsedDocumentSource::LiteParserInfo& getParserInfo() {
        return LiteParsedDocumentSource::getParserInfo_forTest(_stageName);
    }

    // Lazily take ownership of '_stageName' so it is unregistered at teardown regardless of which
    // parsers the test registers.
    void ensureRegistration() {
        if (!_registration) {
            _registration.emplace(_stageName);
        }
    }

    // Note that _stageName should be unique between every test and set at the beginning. This is
    // because we have no way of clearing out the global variable aggStageCounters.
    std::string _stageName;
    boost::optional<ScopedParserRegistration> _registration;
};

TEST_F(LiteParsedDocumentSourceParseTest, CanRegisterBothPrimaryAndFallback) {
    _stageName = "$canRegisterBothPrimaryAndFallback";

    IncrementalRolloutFeatureFlag mockFlag("testFlag"sv, RolloutPhase::inDevelopment, false);
    registerFallbackParser(&mockFlag);
    registerPrimaryParser();
}

using LiteParsedDocumentSourceParseDeathTest = LiteParsedDocumentSourceParseTest;

DEATH_TEST_F(LiteParsedDocumentSourceParseDeathTest, MustRegisterPrimaryAfterFallback, "11395100") {
    _stageName = "$mustRegisterPrimaryAfterFallback";

    IncrementalRolloutFeatureFlag mockFlag("testFlag"sv, RolloutPhase::inDevelopment, false);
    registerPrimaryParser();
    registerFallbackParser(&mockFlag);
}

DEATH_TEST_F(LiteParsedDocumentSourceParseDeathTest, CannotOverridePrimaryParser, "11534800") {
    _stageName = "$cannotOverridePrimaryParser";

    // Register the primary parser first.
    registerPrimaryParser();

    // Try to register another primary parser for the same stage, which should assert.
    registerPrimaryParser();
}

TEST_F(LiteParsedDocumentSourceParseTest, FirstFallbackParserTakesPrecedence) {
    _stageName = "$firstFallbackParserTakesPrecedence";

    // Disable the feature flag such that the parser returns the fallback parser.
    IncrementalRolloutFeatureFlag mockFlag("testFlag"sv, RolloutPhase::inDevelopment, false);
    registerFallbackParser(&mockFlag);
    registerPrimaryParser();

    // Try creating another fallback parser.
    LiteParsedDocumentSource::registerFallbackParser(
        _stageName,
        &mockFlag,
        {.parser = createMockParser,
         .allowedWithApiStrict = AllowedWithApiStrict::kNeverInVersion1,
         .allowedWithClientType = AllowedWithClientType::kAny});

    // Ensure that the parser info is the original fallback parser.
    auto parserInfo = getParserInfo();
    ASSERT_EQ(parserInfo.allowedWithApiStrict, AllowedWithApiStrict::kNeverInVersion1);
    ASSERT_EQ(parserInfo.allowedWithClientType, AllowedWithClientType::kInternal);
}

TEST_F(LiteParsedDocumentSourceParseTest, FirstFallbackParserTakesPrecedenceWithNoPrimary) {
    _stageName = "$firstFallbackParserTakesPrecedenceWithNoPrimary";

    // Disable the feature flag such that the parser returns the fallback parser.
    IncrementalRolloutFeatureFlag mockFlag("testFlag"sv, RolloutPhase::inDevelopment, false);
    registerFallbackParser(&mockFlag);

    // Try creating another fallback parser.
    LiteParsedDocumentSource::registerFallbackParser(
        _stageName,
        &mockFlag,
        {.parser = createMockParser,
         .allowedWithApiStrict = AllowedWithApiStrict::kNeverInVersion1,
         .allowedWithClientType = AllowedWithClientType::kAny});

    // Ensure that the parser info is the original fallback parser.
    auto parserInfo = getParserInfo();
    ASSERT_EQ(parserInfo.allowedWithApiStrict, AllowedWithApiStrict::kNeverInVersion1);
    ASSERT_EQ(parserInfo.allowedWithClientType, AllowedWithClientType::kInternal);
}

TEST_F(LiteParsedDocumentSourceParseTest, BinaryCompatibleFlagEnabledSelectsPrimary) {
    _stageName = "$binaryCompatibleFlagEnabledSelectsPrimary";

    BinaryCompatibleFeatureFlag mockFlag(true);
    registerFallbackParser(&mockFlag);
    registerPrimaryParser();

    ASSERT_EQ(getParserInfo().allowedWithApiStrict, AllowedWithApiStrict::kAlways);
}

TEST_F(LiteParsedDocumentSourceParseTest, BinaryCompatibleFlagDisabledSelectsFallback) {
    _stageName = "$binaryCompatibleFlagDisabledSelectsFallback";

    BinaryCompatibleFeatureFlag mockFlag(false);
    registerFallbackParser(&mockFlag);
    registerPrimaryParser();

    ASSERT_EQ(getParserInfo().allowedWithApiStrict, AllowedWithApiStrict::kNeverInVersion1);
}

// TODO(SERVER-114028): Replace with selection tests once FCV-gated flags are supported.
DEATH_TEST_F(LiteParsedDocumentSourceParseDeathTest, FCVGatedFlagIsNotSupported, "13748300") {
    _stageName = "$fcvGatedFlagIsNotSupported";

    FCVGatedFeatureFlag mockFlag{false /* enabled */, "" /* no version */};
    registerFallbackParser(&mockFlag);
}

DEATH_TEST_F(LiteParsedDocumentSourceParseDeathTest, UnclassifiedFlagIsNotSupported, "13748300") {
    _stageName = "$unclassifiedFlagIsNotSupported";

    UnclassifiedMockFeatureFlag mockFlag;
    registerFallbackParser(&mockFlag);
}

TEST_F(LiteParsedDocumentSourceParseTest, VerifyParserRegistrationHandleCannotLeak) {
    _stageName = "$verifyParserRegistrationHandleCannotLeak";
    const auto spec = BSON(_stageName << BSONObj());

    // Register parser and then let it go out of scope.
    {
        auto registration = ScopedParserRegistration::registerPrimary(
            _stageName,
            {.parser = createMockParser,
             .allowedWithApiStrict = AllowedWithApiStrict::kAlways,
             .allowedWithClientType = AllowedWithClientType::kAny});
        ASSERT_DOES_NOT_THROW(LiteParsedDocumentSource::parse(kTestNss, spec));
    }
    // Confirm spec can no longer be parsed (parser was unregistered).
    ASSERT_THROWS_CODE(LiteParsedDocumentSource::parse(kTestNss, spec), AssertionException, 40324);

    // Re-registering the same name succeeds once the previous entry is gone.
    auto registration = ScopedParserRegistration::registerPrimary(
        _stageName,
        {.parser = createMockParser,
         .allowedWithApiStrict = AllowedWithApiStrict::kAlways,
         .allowedWithClientType = AllowedWithClientType::kAny});
    ASSERT_DOES_NOT_THROW(LiteParsedDocumentSource::parse(kTestNss, spec));
}

// Allocate StageParams ID for TestLiteParsed.
ALLOCATE_STAGE_PARAMS_ID(test, TestStageParams::id);

/**
 * Verifies that LiteParsedDocumentSource can return StageParams via getStageParams().
 *
 * This test ensures that:
 *   1. getStageParams() returns a valid StageParams object
 *   2. The returned object is of the correct derived type (TestStageParams in this case)
 *   3. The StageParams has a properly allocated, non-zero ID
 *
 * This validates the integration between LiteParsedDocumentSource and the StageParams
 * type system.
 */
TEST(StageParams, CanGetStageParamsFromLiteParsed) {
    BSONObj spec = BSON("$testStage" << BSONObj());
    auto lp = TestLiteParsed(spec.firstElement());
    auto baseParams = lp.getStageParams();
    ASSERT_TRUE(dynamic_cast<TestStageParams*>(baseParams.get()) != nullptr);
    ASSERT_NE(baseParams->getId(), 0);
}

TEST(ViewPolicy, DefaultPolicyReturnsDefaultPrepend) {
    BSONObj spec = BSON("$testStage" << BSONObj());
    auto lp = TestLiteParsed(spec.firstElement());

    ASSERT_EQ(lp.getFirstStageViewApplicationPolicy(),
              FirstStageViewApplicationPolicy::kDefaultPrepend);
}

TEST(ViewPolicy, CanSpecifyDoNothingPolicy) {
    BSONObj spec = BSON("$testStage" << BSONObj());
    auto lp = TestLiteParsed(spec.firstElement(), FirstStageViewApplicationPolicy::kDoNothing);

    ASSERT_EQ(lp.getFirstStageViewApplicationPolicy(), FirstStageViewApplicationPolicy::kDoNothing);
}

TEST(LiteParsedPipelineClone, CloneCreatesDeepCopy) {
    // Create a pipeline with a simple stage.
    std::vector<BSONObj> pipelineStages = {
        BSON("$match" << BSON("x" << 1)),
        BSON("$project" << BSON("y" << 1)),
    };
    LiteParsedPipeline original(kTestNss, pipelineStages);

    // Clone the pipeline.
    LiteParsedPipeline cloned = original.clone();

    // Verify both pipelines have the same number of stages.
    ASSERT_EQ(original.getStages().size(), cloned.getStages().size());
    ASSERT_EQ(original.getStages().size(), 2);

    // Verify the stages are different objects (deep copy).
    for (size_t i = 0; i < original.getStages().size(); ++i) {
        ASSERT_NE(original.getStages()[i].get(), cloned.getStages()[i].get());
    }

    // Verify that the stages have the same parse time names.
    for (size_t i = 0; i < original.getStages().size(); ++i) {
        ASSERT_EQ(original.getStages()[i]->getParseTimeName(),
                  cloned.getStages()[i]->getParseTimeName());
    }
}

TEST(LiteParsedPipelineClone, ClonedPipelineIsIndependent) {
    // Create a pipeline with stages.
    std::vector<BSONObj> pipelineStages = {
        BSON("$match" << BSON("x" << 1)),
    };
    LiteParsedPipeline original(kTestNss, pipelineStages);

    // Clone the pipeline.
    LiteParsedPipeline cloned = original.clone();

    // Verify they have the same properties before any modification.
    ASSERT_EQ(original.getStages().size(), cloned.getStages().size());

    // The original and cloned pipelines should be completely independent.
    // After cloning, the two vectors should have different underlying storage.
    ASSERT_NE(&original.getStages(), &cloned.getStages());
}

TEST(LiteParsedPipelineClone, CloneClonesSubpipelinesForNestedStages) {
    // Create a pipeline with a $lookup stage that has a subpipeline.
    std::vector<BSONObj> pipelineStages = {
        BSON("$lookup" << BSON("from" << "otherCollection"
                                      << "let" << BSONObj() << "pipeline"
                                      << BSON_ARRAY(BSON("$match" << BSON("a" << 1))) << "as"
                                      << "joined")),
    };
    LiteParsedPipeline original(kTestNss, pipelineStages);

    // Clone the pipeline.
    LiteParsedPipeline cloned = original.clone();

    // Verify both have the $lookup stage.
    ASSERT_EQ(original.getStages().size(), 1);
    ASSERT_EQ(cloned.getStages().size(), 1);

    // Verify the stages are different objects.
    ASSERT_NE(original.getStages()[0].get(), cloned.getStages()[0].get());

    // Verify both stages have subpipelines.
    auto originalSubPipelinesOpt = original.getStages()[0]->getSubPipelines();
    auto clonedSubPipelinesOpt = cloned.getStages()[0]->getSubPipelines();
    ASSERT(originalSubPipelinesOpt);
    ASSERT(clonedSubPipelinesOpt);
    const auto& originalSubPipelines = *originalSubPipelinesOpt;
    const auto& clonedSubPipelines = *clonedSubPipelinesOpt;

    ASSERT_EQ(originalSubPipelines.size(), 1);
    ASSERT_EQ(clonedSubPipelines.size(), 1);

    // Verify the subpipelines are different objects (deep copy).
    ASSERT_NE(&*originalSubPipelines[0], &*clonedSubPipelines[0]);

    // Verify the subpipeline stages are also cloned (different pointers).
    ASSERT_EQ(originalSubPipelines[0]->getStages().size(), 1);
    ASSERT_EQ(clonedSubPipelines[0]->getStages().size(), 1);
    ASSERT_NE(originalSubPipelines[0]->getStages()[0].get(),
              clonedSubPipelines[0]->getStages()[0].get());
}

TEST(LiteParsedDocumentSourceNestedPipelinesBindResolvedNamespace,
     BindsViewWhenSubpipelineTargetIsAView) {
    // $lookup with a subpipeline that targets "viewColl".
    const NamespaceString kForeignNss =
        NamespaceString::createNamespaceString_forTest("test", "viewColl");
    const NamespaceString kBackingNss =
        NamespaceString::createNamespaceString_forTest("test", "backingColl");

    std::vector<BSONObj> pipelineStages = {
        BSON("$lookup" << BSON("from" << "viewColl"
                                      << "let" << BSONObj() << "pipeline"
                                      << BSON_ARRAY(BSON("$match" << BSON("a" << 1))) << "as"
                                      << "joined")),
    };
    LiteParsedPipeline lpp(kTestNss, pipelineStages);
    auto& stage = lpp.getStages()[0];

    // Map says viewColl is a view backed by backingColl.
    ResolvedNamespaceViewOptions opts;
    opts.involvedNamespaceIsAView = true;
    opts.shouldParseLpp = true;
    ResolvedNamespaceMap map;
    map.emplace(kForeignNss,
                ResolvedNamespace(kForeignNss,
                                  kBackingNss,
                                  std::vector<BSONObj>{BSON("$match" << BSON("v" << 1))},
                                  BSONObj{},
                                  opts));

    // bindResolvedNamespace with an empty sentinel should still upgrade the resolved backing
    // namespace from the map.
    stage->bindResolvedNamespace(ResolvedNamespace{}, map);

    auto backingNss = stage->getResolvedBackingNss();
    ASSERT_TRUE(backingNss.isInvolvedNamespaceAView());
    ASSERT_EQ(backingNss.getNamespace(), kForeignNss);
}

TEST(LiteParsedDocumentSourceNestedPipelinesBindResolvedNamespace,
     DoesNotBindWhenSubpipelineTargetIsNotAView) {
    std::vector<BSONObj> pipelineStages = {
        BSON("$lookup" << BSON("from" << "regularColl"
                                      << "let" << BSONObj() << "pipeline"
                                      << BSON_ARRAY(BSON("$match" << BSON("a" << 1))) << "as"
                                      << "joined")),
    };
    LiteParsedPipeline lpp(kTestNss, pipelineStages);
    auto& stage = lpp.getStages()[0];

    // Empty map → subpipeline target isn't a view, so the resolved backing namespace stays at its
    // identity default (not a view).
    ResolvedNamespaceMap map;
    stage->bindResolvedNamespace(ResolvedNamespace{}, map);

    ASSERT_FALSE(stage->getResolvedBackingNss().isInvolvedNamespaceAView());
}

TEST(LiteParsedDocumentSourceNestedPipelinesBindResolvedNamespace,
     UnionWithShorthandBindsViewAndMaterializesPipeline) {
    const NamespaceString kForeignNss =
        NamespaceString::createNamespaceString_forTest("test", "viewColl");
    const NamespaceString kBackingNss =
        NamespaceString::createNamespaceString_forTest("test", "backingColl");

    // Shorthand: {$unionWith: "viewColl"} (no pipeline field).
    std::vector<BSONObj> pipelineStages = {
        BSON("$unionWith" << "viewColl"),
    };
    LiteParsedPipeline lpp(kTestNss, pipelineStages);
    auto& stage = lpp.getStages()[0];

    // Before bind: _pipelines must be empty so needsViewSubpipelineMaterialized() returns true.
    ASSERT_TRUE(stage->getMutableSubPipelines().has_value());
    ASSERT_TRUE(stage->getMutableSubPipelines()->empty());

    ResolvedNamespaceViewOptions opts;
    opts.involvedNamespaceIsAView = true;
    opts.shouldParseLpp = true;
    ResolvedNamespaceMap map;
    map.emplace(kForeignNss,
                ResolvedNamespace(kForeignNss,
                                  kBackingNss,
                                  std::vector<BSONObj>{BSON("$match" << BSON("v" << 1))},
                                  BSONObj{},
                                  opts));

    stage->bindResolvedNamespace(ResolvedNamespace{}, map);

    // _resolvedBackingNss must be set to the view entry.
    auto backingNss = stage->getResolvedBackingNss();
    ASSERT_TRUE(backingNss.isInvolvedNamespaceAView());
    ASSERT_EQ(backingNss.getNamespace(), kForeignNss);

    // The view pipeline must have been materialized into _pipelines.
    auto subPipelines = stage->getMutableSubPipelines();
    ASSERT(subPipelines);
    ASSERT_FALSE(subPipelines->empty());
}

TEST(LiteParsedDocumentSourceNestedPipelinesBindResolvedNamespace,
     GraphLookupShorthandBindsViewAndMaterializesPipeline) {
    const NamespaceString kForeignNss =
        NamespaceString::createNamespaceString_forTest("test", "viewColl");
    const NamespaceString kBackingNss =
        NamespaceString::createNamespaceString_forTest("test", "backingColl");

    // Minimal valid $graphLookup — no internal pipeline field, so _pipelines starts empty.
    std::vector<BSONObj> pipelineStages = {
        BSON("$graphLookup" << BSON("from" << "viewColl"
                                           << "startWith"
                                           << "$x"
                                           << "connectFromField"
                                           << "x"
                                           << "connectToField"
                                           << "y"
                                           << "as"
                                           << "result")),
    };
    LiteParsedPipeline lpp(kTestNss, pipelineStages);
    auto& stage = lpp.getStages()[0];

    // Before bind: no pipeline slot yet.
    ASSERT_TRUE(stage->getMutableSubPipelines().has_value());
    ASSERT_TRUE(stage->getMutableSubPipelines()->empty());

    ResolvedNamespaceViewOptions opts;
    opts.involvedNamespaceIsAView = true;
    opts.shouldParseLpp = true;
    ResolvedNamespaceMap map;
    map.emplace(kForeignNss,
                ResolvedNamespace(kForeignNss,
                                  kBackingNss,
                                  std::vector<BSONObj>{BSON("$match" << BSON("v" << 1))},
                                  BSONObj{},
                                  opts));

    stage->bindResolvedNamespace(ResolvedNamespace{}, map);

    auto backingNss = stage->getResolvedBackingNss();
    ASSERT_TRUE(backingNss.isInvolvedNamespaceAView());
    ASSERT_EQ(backingNss.getNamespace(), kForeignNss);

    auto subPipelines = stage->getMutableSubPipelines();
    ASSERT(subPipelines);
    ASSERT_FALSE(subPipelines->empty());
}

TEST(LiteParsedDocumentSourceNestedPipelinesBindResolvedNamespace,
     LookupShorthandBindsViewAndMaterializesPipeline) {
    const NamespaceString kForeignNss =
        NamespaceString::createNamespaceString_forTest("test", "viewColl");
    const NamespaceString kBackingNss =
        NamespaceString::createNamespaceString_forTest("test", "backingColl");

    // Build an ifrContext with featureFlagExtensionsInsideHybridSearch = true so that
    // LiteParsedLookUp::parse sets _noUserPipeline=true and leaves _pipelines empty.
    std::vector<IFRFlagWireEntry> flagValues{
        IFRFlagWireEntry{feature_flags::gFeatureFlagExtensionsInsideHybridSearch.getName(), true}};
    LiteParserOptions options;
    options.ifrContext = IncrementalFeatureRolloutContext::forTest(flagValues);

    // No `pipeline:` field — _pipelines stays empty and the view is materialized on bind.
    std::vector<BSONObj> pipelineStages = {
        BSON("$lookup" << BSON("from" << "viewColl"
                                      << "localField"
                                      << "a"
                                      << "foreignField"
                                      << "b"
                                      << "as"
                                      << "result")),
    };
    LiteParsedPipeline lpp(kTestNss, pipelineStages, false, options);
    auto& stage = lpp.getStages()[0];

    // Before bind: _pipelines must be empty so needsViewSubpipelineMaterialized() returns true.
    auto subPipelinesBefore = stage->getMutableSubPipelines();
    ASSERT(subPipelinesBefore);
    ASSERT_TRUE(subPipelinesBefore->empty());

    ResolvedNamespaceViewOptions opts;
    opts.involvedNamespaceIsAView = true;
    opts.shouldParseLpp = true;
    ResolvedNamespaceMap map;
    map.emplace(kForeignNss,
                ResolvedNamespace(kForeignNss,
                                  kBackingNss,
                                  std::vector<BSONObj>{BSON("$match" << BSON("v" << 1))},
                                  BSONObj{},
                                  opts));

    stage->bindResolvedNamespace(ResolvedNamespace{}, map);

    // _resolvedBackingNss must now reflect the view.
    auto backingNss = stage->getResolvedBackingNss();
    ASSERT_TRUE(backingNss.isInvolvedNamespaceAView());
    ASSERT_EQ(backingNss.getNamespace(), kForeignNss);

    // The view pipeline must have been materialized into _pipelines.
    auto subPipelines = stage->getMutableSubPipelines();
    ASSERT(subPipelines);
    ASSERT_EQ(subPipelines->size(), 1u);
    ASSERT_FALSE((*subPipelines)[0]->getStages().empty());
}

// bindResolvedNamespace() can run more than once against the same logical stage:
// AggCatalogState::maybeProactivelyResolveInvolvedNamespaces copies the resolved-namespace map
// (which owns the parsed view pipelines) and re-binds the copy. The copy carries the
// already-materialized subpipeline, so a naive re-bind would call materializeViewSubpipeline() with
// a non-empty _pipelines and trip the empty-list invariant. Cloning the stage after the first bind
// mimics that map copy; the second bind must be a no-op.
TEST(LiteParsedDocumentSourceNestedPipelinesBindResolvedNamespace,
     LookupShorthandRebindOfMaterializedCopyIsIdempotent) {
    const NamespaceString kForeignNss =
        NamespaceString::createNamespaceString_forTest("test", "viewColl");
    const NamespaceString kBackingNss =
        NamespaceString::createNamespaceString_forTest("test", "backingColl");

    std::vector<IFRFlagWireEntry> flagValues{
        IFRFlagWireEntry{feature_flags::gFeatureFlagExtensionsInsideHybridSearch.getName(), true}};
    LiteParserOptions options;
    options.ifrContext = IncrementalFeatureRolloutContext::forTest(flagValues);

    std::vector<BSONObj> pipelineStages = {
        BSON("$lookup" << BSON("from" << "viewColl"
                                      << "localField"
                                      << "a"
                                      << "foreignField"
                                      << "b"
                                      << "as"
                                      << "result")),
    };
    LiteParsedPipeline lpp(kTestNss, pipelineStages, false, options);
    auto& stage = lpp.getStages()[0];

    ResolvedNamespaceViewOptions opts;
    opts.involvedNamespaceIsAView = true;
    opts.shouldParseLpp = true;
    ResolvedNamespaceMap map;
    map.emplace(kForeignNss,
                ResolvedNamespace(kForeignNss,
                                  kBackingNss,
                                  std::vector<BSONObj>{BSON("$match" << BSON("v" << 1))},
                                  BSONObj{},
                                  opts));

    // First bind materializes the view pipeline.
    stage->bindResolvedNamespace(ResolvedNamespace{}, map);
    ASSERT_EQ(stage->getMutableSubPipelines()->size(), 1u);

    // Clone the stage the way copying the resolved-namespace map does. The clone carries the
    // already-materialized subpipeline.
    auto clonedStage = stage->clone();
    ASSERT_EQ(clonedStage->getMutableSubPipelines()->size(), 1u);

    // Re-binding the clone must not re-materialize (and must not trip tassert 12792401).
    clonedStage->bindResolvedNamespace(ResolvedNamespace{}, map);
    ASSERT_EQ(clonedStage->getMutableSubPipelines()->size(), 1u);
    auto backingNss = clonedStage->getResolvedBackingNss();
    ASSERT_TRUE(backingNss.isInvolvedNamespaceAView());
    ASSERT_EQ(backingNss.getNamespace(), kForeignNss);
}

TEST(LiteParsedDocumentSourceNestedPipelinesBindResolvedNamespace,
     UnionWithShorthandAgainstPlainCollectionDoesNotMaterialize) {
    const NamespaceString kForeignNss =
        NamespaceString::createNamespaceString_forTest("test", "regularColl");

    std::vector<BSONObj> pipelineStages = {
        BSON("$unionWith" << "regularColl"),
    };
    LiteParsedPipeline lpp(kTestNss, pipelineStages);
    auto& stage = lpp.getStages()[0];

    // Empty map — the foreign namespace is not a view.
    ResolvedNamespaceMap map;
    stage->bindResolvedNamespace(ResolvedNamespace{}, map);

    // Not a view: involvedNamespaceIsAView must be false.
    auto backingNss = stage->getResolvedBackingNss();
    ASSERT_FALSE(backingNss.isInvolvedNamespaceAView());

    // Identity default: namespace should equal the foreign nss.
    ASSERT_EQ(backingNss.getNamespace(), kForeignNss);

    // Nothing was materialized: _pipelines must remain empty.
    auto subPipelines = stage->getMutableSubPipelines();
    ASSERT(subPipelines);
    ASSERT_TRUE(subPipelines->empty());
}

TEST(LiteParsedPipelineClone, DeferredCachesAreResetInClonedPipeline) {
    // Create a pipeline that involves a foreign namespace to populate the deferred cache.
    std::vector<BSONObj> pipelineStages = {
        BSON("$lookup" << BSON("from" << "foreignCollection"
                                      << "localField"
                                      << "x"
                                      << "foreignField"
                                      << "y"
                                      << "as"
                                      << "joined")),
    };
    LiteParsedPipeline original(kTestNss, pipelineStages);

    // Access the involved namespaces to populate the deferred cache in the original.
    const auto& originalNamespaces = original.getInvolvedNamespaces();
    ASSERT_EQ(originalNamespaces.size(), 1);

    // Clone the pipeline.
    LiteParsedPipeline cloned = original.clone();

    // Access the involved namespaces in the clone.
    const auto& clonedNamespaces = cloned.getInvolvedNamespaces();
    ASSERT_EQ(clonedNamespaces.size(), 1);

    // Both should contain the same namespace.
    NamespaceString expectedNss =
        NamespaceString::createNamespaceString_forTest(kTestNss.dbName(), "foreignCollection");
    ASSERT_TRUE(originalNamespaces.count(expectedNss) > 0);
    ASSERT_TRUE(clonedNamespaces.count(expectedNss) > 0);

    // The cache results should be at different memory locations (independent caches).
    ASSERT_NE(&originalNamespaces, &clonedNamespaces);
}

TEST(LiteParsedPipelineClone, ClonedPipelineHasChangeStreamCacheReset) {
    // Create a pipeline without change stream.
    std::vector<BSONObj> pipelineStages = {
        BSON("$match" << BSON("x" << 1)),
    };
    LiteParsedPipeline original(kTestNss, pipelineStages);

    // Access hasChangeStream to populate the deferred cache.
    ASSERT_FALSE(original.hasChangeStream());

    // Clone the pipeline.
    LiteParsedPipeline cloned = original.clone();

    // The clone should correctly report no change stream (cache was reset and recomputed).
    ASSERT_FALSE(cloned.hasChangeStream());
}

TEST(LiteParsedPipelineClone, CloneRemainsValidAfterOriginalIsDestroyed) {
    // Create a pipeline with a $lookup stage that has a subpipeline.
    std::vector<BSONObj> pipelineStages = {
        BSON("$lookup" << BSON("from" << "otherCollection"
                                      << "let" << BSONObj() << "pipeline"
                                      << BSON_ARRAY(BSON("$match" << BSON("a" << 1))) << "as"
                                      << "joined")),
    };

    std::unique_ptr<LiteParsedPipeline> cloned;
    {
        // Create original in an inner scope.
        LiteParsedPipeline original(kTestNss, pipelineStages);

        // Clone the pipeline.
        cloned = std::make_unique<LiteParsedPipeline>(original.clone());

        // Verify clone was created successfully while original exists.
        ASSERT_EQ(cloned->getStages().size(), 1);
    }
    // Original is now destroyed.

    // Verify the clone is still fully valid after the original is destroyed.
    ASSERT_EQ(cloned->getStages().size(), 1);

    // Verify the stage data is still accessible.
    auto clonedSubPipelinesOpt = cloned->getStages()[0]->getSubPipelines();
    ASSERT(clonedSubPipelinesOpt);
    const auto& clonedSubPipelines = *clonedSubPipelinesOpt;
    ASSERT_EQ(clonedSubPipelines.size(), 1);
    ASSERT_EQ(clonedSubPipelines[0]->getStages().size(), 1);

    // Verify we can access computed properties (exercises the deferred caches).
    const auto& involvedNamespaces = cloned->getInvolvedNamespaces();
    ASSERT_EQ(involvedNamespaces.size(), 1);
}

TEST(LiteParsedPipelineClone, OriginalRemainsValidAfterCloneIsDestroyed) {
    // Create a pipeline with a $lookup stage that has a subpipeline.
    std::vector<BSONObj> pipelineStages = {
        BSON("$lookup" << BSON("from" << "otherCollection"
                                      << "let" << BSONObj() << "pipeline"
                                      << BSON_ARRAY(BSON("$match" << BSON("a" << 1))) << "as"
                                      << "joined")),
    };

    LiteParsedPipeline original(kTestNss, pipelineStages);

    {
        // Clone the pipeline in an inner scope.
        LiteParsedPipeline cloned = original.clone();

        // Verify clone was created successfully.
        ASSERT_EQ(cloned.getStages().size(), 1);
    }
    // Clone is now destroyed.

    // Verify the original is still fully valid after the clone is destroyed.
    ASSERT_EQ(original.getStages().size(), 1);

    // Verify the stage data is still accessible.
    auto originalSubPipelinesOpt = original.getStages()[0]->getSubPipelines();
    ASSERT(originalSubPipelinesOpt);
    const auto& originalSubPipelines = *originalSubPipelinesOpt;
    ASSERT_EQ(originalSubPipelines.size(), 1);
    ASSERT_EQ(originalSubPipelines[0]->getStages().size(), 1);

    // Verify we can access computed properties (exercises the deferred caches).
    const auto& involvedNamespaces = original.getInvolvedNamespaces();
    ASSERT_EQ(involvedNamespaces.size(), 1);
}

//
// Tests for ExtensionMetrics.
//

// Define a mock extension stage for testing ExtensionMetrics.
DEFINE_LITE_PARSED_STAGE_DEFAULT_DERIVED(MockExtensionForMetrics);
ALLOCATE_STAGE_PARAMS_ID(mockExtensionForMetrics, MockExtensionForMetricsStageParams::id);

class ExtensionMetricsTest : public unittest::Test {
protected:
    struct MockMetricResults {
        long long successDelta;
        long long failureDelta;
    };

    void registerExtensionParser() {
        _extensionRegistration = ScopedParserRegistration::registerPrimary(
            _extensionStageName,
            {.parser = MockExtensionForMetricsLiteParsed::parse,
             .fromExtension = true,
             .allowedWithApiStrict = AllowedWithApiStrict::kAlways,
             .allowedWithClientType = AllowedWithClientType::kAny});
    }

    void registerNonExtensionParser() {
        _nonExtensionRegistration = ScopedParserRegistration::registerPrimary(
            _nonExtensionStageName,
            {.parser = MockExtensionForMetricsLiteParsed::parse,
             .fromExtension = false,
             .allowedWithApiStrict = AllowedWithApiStrict::kAlways,
             .allowedWithClientType = AllowedWithClientType::kAny});
    }

    /**
     * Helper to parse a pipeline with extension metrics tracking. Returns the change in
     * success and failure counters after the ExtensionMetrics object is destroyed.
     */
    MockMetricResults parsePipelineAndGetCounterDeltas(const ExtensionMetricsAllocation& allocation,
                                                       const std::vector<BSONObj>& pipelineStages,
                                                       bool markSuccess) {

        const auto successBefore = allocation.successMetricCounter->get();
        const auto failedBefore = allocation.failedMetricCounter->get();

        {
            ExtensionMetrics metrics(allocation);
            LiteParserOptions options;
            options.extensionMetrics = &metrics;

            LiteParsedPipeline pipeline(kTestNss, pipelineStages, false, options);

            if (markSuccess) {
                metrics.markSuccess();
            }
        }
        // Metrics destroyed here, counters updated.

        return {allocation.successMetricCounter->get() - successBefore,
                allocation.failedMetricCounter->get() - failedBefore};
    }

    MockMetricResults mockSuccess(const ExtensionMetricsAllocation& allocation,
                                  const std::vector<BSONObj>& pipeline) {
        return parsePipelineAndGetCounterDeltas(allocation, pipeline, /*markSuccess=*/true);
    }

    MockMetricResults mockFailure(const ExtensionMetricsAllocation& allocation,
                                  const std::vector<BSONObj>& pipeline) {
        return parsePipelineAndGetCounterDeltas(allocation, pipeline, /*markSuccess=*/false);
    }

    /**
     * Helper to create an ExtensionMetricsAllocation with a unique command name.
     * Uses the test counter to ensure unique names across tests.
     */
    ExtensionMetricsAllocation makeAllocation() {
        return ExtensionMetricsAllocation(
            "extensionMetricsTestCmd" + std::to_string(_testCounter++), ClusterRole::None);
    }

    const std::string _extensionStageName = "$testExtensionMetrics";
    const std::string _nonExtensionStageName = "$testNonExtensionMetrics";
    boost::optional<ScopedParserRegistration> _extensionRegistration;
    boost::optional<ScopedParserRegistration> _nonExtensionRegistration;

private:
    static int _testCounter;
};

int ExtensionMetricsTest::_testCounter = 0;

TEST_F(ExtensionMetricsTest, NonExtensionStageDoesNotTrackUsedExtensions) {
    registerNonExtensionParser();
    auto allocation = makeAllocation();

    auto mockDeltas = mockSuccess(allocation, {BSON("$testNonExtensionMetrics" << BSONObj())});

    // Non-extension stages should not affect counters.
    ASSERT_EQ(mockDeltas.successDelta, 0);
    ASSERT_EQ(mockDeltas.failureDelta, 0);
}

TEST_F(ExtensionMetricsTest, ExtensionStageSuccessIncrementsSuccessCounter) {
    registerExtensionParser();
    auto allocation = makeAllocation();

    auto mockDeltas = mockSuccess(allocation, {BSON("$testExtensionMetrics" << BSONObj())});

    ASSERT_EQ(mockDeltas.successDelta, 1);
    ASSERT_EQ(mockDeltas.failureDelta, 0);
}

TEST_F(ExtensionMetricsTest, ExtensionStageFailureIncrementsFailureCounter) {
    registerExtensionParser();
    auto allocation = makeAllocation();

    auto mockDeltas = mockFailure(allocation, {BSON("$testExtensionMetrics" << BSONObj())});

    ASSERT_EQ(mockDeltas.successDelta, 0);
    ASSERT_EQ(mockDeltas.failureDelta, 1);
}

TEST_F(ExtensionMetricsTest, MixedPipelineWithExtensionStageTracksExtension) {
    registerExtensionParser();
    auto allocation = makeAllocation();

    std::vector<BSONObj> mixedPipeline = {
        BSON("$match" << BSON("x" << 1)),
        BSON("$testExtensionMetrics" << BSONObj()),
        BSON("$limit" << 10),
    };

    auto mockDeltas = mockSuccess(allocation, mixedPipeline);

    // Extension was used in pipeline, so success counter should increment.
    ASSERT_EQ(mockDeltas.successDelta, 1);
    ASSERT_EQ(mockDeltas.failureDelta, 0);
}

TEST_F(ExtensionMetricsTest, PipelineWithOnlyBuiltInStagesDoesNotTrackExtension) {
    // Don't register any extension parsers for this test.
    auto allocation = makeAllocation();

    std::vector<BSONObj> builtInOnlyPipeline = {
        BSON("$match" << BSON("x" << 1)),
        BSON("$limit" << 10),
    };

    auto mockDeltas = mockSuccess(allocation, builtInOnlyPipeline);

    // No extension was used, so neither counter should change.
    ASSERT_EQ(mockDeltas.successDelta, 0);
    ASSERT_EQ(mockDeltas.failureDelta, 0);
}

TEST_F(ExtensionMetricsTest, NullExtensionMetricsDoesNotCrash) {
    registerExtensionParser();

    // Parse without any extension metrics tracker (extensionMetrics = nullptr).
    LiteParserOptions options;
    // options.extensionMetrics is nullptr by default.

    // Parse a pipeline with an extension stage - should not crash.
    std::vector<BSONObj> pipelineStages = {BSON("$testExtensionMetrics" << BSONObj())};
    LiteParsedPipeline pipeline(kTestNss, pipelineStages, false, options);

    // Verify the stage was parsed successfully.
    ASSERT_EQ(pipeline.getStages().size(), 1);
}

DEFINE_LITE_PARSED_STAGE_DEFAULT_DERIVED(MockForIsExtensionStage);
ALLOCATE_STAGE_PARAMS_ID(mockForIsExtensionStage, MockForIsExtensionStageStageParams::id);

class IsRegisteredExtensionStageTest : public unittest::Test {
protected:
    void registerExtensionParser() {
        _extensionRegistration = ScopedParserRegistration::registerPrimary(
            _extensionStageName,
            {.parser = MockForIsExtensionStageLiteParsed::parse,
             .fromExtension = true,
             .allowedWithApiStrict = AllowedWithApiStrict::kAlways,
             .allowedWithClientType = AllowedWithClientType::kAny});
    }

    void registerNonExtensionParser() {
        _nonExtensionRegistration = ScopedParserRegistration::registerPrimary(
            _nonExtensionStageName,
            {.parser = MockForIsExtensionStageLiteParsed::parse,
             .fromExtension = false,
             .allowedWithApiStrict = AllowedWithApiStrict::kAlways,
             .allowedWithClientType = AllowedWithClientType::kAny});
    }

    const std::string _extensionStageName = "$testExtensionStage";
    const std::string _nonExtensionStageName = "$testNonExtensionStage";
    boost::optional<ScopedParserRegistration> _extensionRegistration;
    boost::optional<ScopedParserRegistration> _nonExtensionRegistration;
};

TEST_F(IsRegisteredExtensionStageTest, ReturnsFalseForUnregisteredStage) {
    ASSERT_FALSE(LiteParsedDocumentSource::isRegisteredExtensionStage("$unregisteredStage"sv));
}

TEST_F(IsRegisteredExtensionStageTest, ReturnsFalseForNonExtensionStage) {
    registerNonExtensionParser();

    ASSERT_FALSE(LiteParsedDocumentSource::isRegisteredExtensionStage(_nonExtensionStageName));
}

TEST_F(IsRegisteredExtensionStageTest, ReturnsTrueForExtensionStage) {
    registerExtensionParser();

    ASSERT_TRUE(LiteParsedDocumentSource::isRegisteredExtensionStage(_extensionStageName));
}

TEST_F(IsRegisteredExtensionStageTest,
       CorrectlyDistinguishesBetweenExtensionAndNonExtensionStages) {
    registerExtensionParser();
    registerNonExtensionParser();

    ASSERT_TRUE(LiteParsedDocumentSource::isRegisteredExtensionStage(_extensionStageName));
    ASSERT_FALSE(LiteParsedDocumentSource::isRegisteredExtensionStage(_nonExtensionStageName));
}

TEST_F(IsRegisteredExtensionStageTest, ReturnsFalseForBuiltInStages) {
    ASSERT_FALSE(LiteParsedDocumentSource::isRegisteredExtensionStage("$match"sv));
    ASSERT_FALSE(LiteParsedDocumentSource::isRegisteredExtensionStage("$project"sv));
    ASSERT_FALSE(LiteParsedDocumentSource::isRegisteredExtensionStage("$limit"sv));
}

}  // namespace mongo
