// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/pipeline/document_source_rank_fusion_gen.h"
#include "mongo/db/pipeline/lite_parsed_document_source_nested_pipelines.h"
#include "mongo/db/pipeline/lite_parsed_pipeline.h"
#include "mongo/db/pipeline/owned_lite_parsed_pipeline.h"
#include "mongo/db/pipeline/stage_params.h"

#include <algorithm>
#include <map>
#include <memory>
#include <vector>

#include <boost/smart_ptr/intrusive_ptr.hpp>

namespace mongo {

class ExpressionContext;
class Pipeline;

/**
 * Stage params produced by LiteParsedRankFusion and consumed by
 * DocumentSourceRankFusion::createFromStageParams.
 */
class RankFusionStageParams : public StageParams {
public:
    RankFusionStageParams(RankFusionSpec spec,
                          const std::vector<std::string>& pipelineNames,
                          const std::vector<OwnedLiteParsedPipeline>& pipelines,
                          BSONObj originalBson)
        : _spec(std::move(spec)),
          _namedPipelines([&]() {
              tassert(13075702,
                      "$rankFusion: mismatch between pipelineNames and pipelines",
                      pipelineNames.size() == pipelines.size());
              std::map<std::string, LiteParsedPipeline> namedPipelines;
              for (size_t idx = 0; idx < pipelineNames.size(); ++idx) {
                  namedPipelines.insert_or_assign(pipelineNames[idx], pipelines[idx]->clone());
              }
              return namedPipelines;
          }()),
          _originalBson(std::move(originalBson)) {}

    static const Id& id;
    Id getId() const final {
        return id;
    }

    const RankFusionSpec& getSpec() const {
        return _spec;
    }

    BSONElement getOriginalBson() const {
        return _originalBson.firstElement();
    }

    /**
     * Builds the input pipelines map from the already-lite-parsed subpipelines forwarded on this
     * object (see SERVER-121920), avoiding a second lite-parse of the IDL. Used by
     * DocumentSourceRankFusion::createFromStageParams.
     */
    std::map<std::string, std::unique_ptr<Pipeline>> buildInputPipelines(
        const boost::intrusive_ptr<ExpressionContext>& pExpCtx) const;

private:
    RankFusionSpec _spec;
    // Forwarded from LiteParsedRankFusion, keyed by pipeline name and stored in name-sorted
    // (desugarer execution) order so it aligns with the name-sorted iteration in
    // buildInputPipelines.
    const std::map<std::string, LiteParsedPipeline> _namedPipelines;
    BSONObj _originalBson;
};

/**
 * Lite-parsed representation of the $rankFusion stage.
 */
class LiteParsedRankFusion final
    : public LiteParsedDocumentSourceOrderedNestedPipelines<LiteParsedRankFusion> {
public:
    static std::unique_ptr<LiteParsedRankFusion> parse(const NamespaceString& nss,
                                                       const BSONElement& spec,
                                                       const LiteParserOptions& options);

    LiteParsedRankFusion(const BSONElement& spec,
                         const NamespaceString& nss,
                         RankFusionSpec parsedSpec,
                         std::map<std::string, OwnedLiteParsedPipeline> namedPipelines,
                         bool extensionsInHybridSearchEnabled = false)
        : LiteParsedDocumentSourceOrderedNestedPipelines(spec, nss, std::move(namedPipelines)),
          _parsedSpec(std::move(parsedSpec)),
          _extensionsInHybridSearchEnabled(extensionsInHybridSearchEnabled) {}

    PrivilegeVector requiredPrivileges(bool isMongos, bool bypassDocumentValidation) const final {
        return requiredPrivilegesBasic(isMongos, bypassDocumentValidation);
    }

    bool requiresAuthzChecks() const override {
        return false;
    }

    bool isSearchStage() const final {
        return !_pipelines.empty() && _pipelines[0]->hasSearchStage();
    }

    // Suppress recursive subpipeline view resolution: views are stitched once on the desugared
    // $unionWith stages, and applying them to '_pipelines[]' too would duplicate view stages.
    // TODO SERVER-121094 Remove once the flag is gone and desugaring is unconditional.
    bool shouldResolveSubpipelineViews() const final {
        return false;
    }

    bool isHybridSearchStage() const final {
        return true;
    }

    // $rankFusion desugars into a pipeline that includes $sort.
    bool isRankedStage() const final {
        return true;
    }

    // $rankFusion computes a reciprocal rank fusion score for each document.
    bool isScoredStage() const final {
        return true;
    }

    // $rankFusion produces scoreDetails metadata when the user requests it via the spec.
    bool isScoreDetailsStage() const final {
        return _parsedSpec.getScoreDetails();
    }

    // $rankFusion does not modify documents, only combines and reorders them.
    bool isSelectionStage() const final {
        return true;
    }

    Constraints constraints() const override {
        return {.canRunOnTimeseries = false};
    }

    void validate(const OperationContext* opCtx) const override;

    bool hasExtensionVectorSearchStage() const override {
        return std::any_of(_pipelines.begin(), _pipelines.end(), [](const auto& ownedPipeline) {
            return ownedPipeline->hasExtensionVectorSearchStage();
        });
    }

    bool hasExtensionSearchStage() const override {
        return std::any_of(_pipelines.begin(), _pipelines.end(), [](const auto& ownedPipeline) {
            return ownedPipeline->hasExtensionSearchStage();
        });
    }

    std::unique_ptr<StageParams> getStageParams() const override {
        return std::make_unique<RankFusionStageParams>(
            _parsedSpec, _pipelineNames, _pipelines, getOriginalBson().wrap().getOwned());
    }

    const RankFusionSpec& getSpec() const {
        return _parsedSpec;
    }

    bool extensionsInHybridSearchEnabled() const {
        return _extensionsInHybridSearchEnabled;
    }

private:
    RankFusionSpec _parsedSpec;
    // True when, at parse time, the IFR context reports featureFlagExtensionsInsideHybridSearch is
    // enabled. Used by rankFusionStageExpander to decide whether to desugar at lite-parse time.
    // TODO SERVER-121094 Remove this field (and extensionsInHybridSearchEnabled()) once the flag is
    // removed and lite-parse desugaring is unconditional.
    bool _extensionsInHybridSearchEnabled = false;
};

}  // namespace mongo
