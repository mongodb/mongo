// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/pipeline/document_source.h"
#include "mongo/db/pipeline/document_source_match.h"
#include "mongo/db/pipeline/document_source_persisted_stats_gen.h"
#include "mongo/db/pipeline/stage_params.h"

#include <string_view>

#include <boost/none.hpp>
#include <boost/optional/optional.hpp>
#include <boost/smart_ptr/intrusive_ptr.hpp>

namespace mongo {

// Forward declaration needed due to compiler error caused by namespace difference.
boost::intrusive_ptr<exec::agg::Stage> documentSourcePersistedStatsToStageFn(
    const boost::intrusive_ptr<DocumentSource>& documentSource);

DECLARE_STAGE_PARAMS_DERIVED_DEFAULT(PersistedStats);

class DocumentSourcePersistedStats final : public DocumentSource {
public:
    static constexpr std::string_view kStageName = "$persistedStats"sv;

    class LiteParsed final : public LiteParsedDocumentSourceDefault<LiteParsed> {
    public:
        static std::unique_ptr<LiteParsed> parse(const NamespaceString& nss,
                                                 const BSONElement& spec,
                                                 const LiteParserOptions& options);

        LiteParsed(const BSONElement& specElem, NamespaceString nss)
            : LiteParsedDocumentSourceDefault(specElem), _nss(std::move(nss)) {}

        PrivilegeVector requiredPrivileges(bool isMongos,
                                           bool bypassDocumentValidation) const override {
            return {Privilege(ResourcePattern::forDatabaseName(_nss.dbName()),
                              ActionType::persistedStats),
                    Privilege(ResourcePattern::forExactNamespace(_nss), ActionType::find)};
        }

        stdx::unordered_set<NamespaceString> getInvolvedNamespaces() const override {
            return {};
        };

        bool isInitialSource() const override {
            return true;
        }

        bool shouldBypassQuerySettingsRejection() const override {
            return true;
        }

        std::unique_ptr<StageParams> getStageParams() const override {
            return std::make_unique<PersistedStatsStageParams>(_originalBson);
        }

        // rejects unless featureFlagPersistentStats is enabled
        void validate(const OperationContext* opCtx) const override;

        // TODO SERVER-140902: once this is resolved, we may be able to re-enable this.
        void bindResolvedNamespace(const ResolvedNamespace& view,
                                   const ResolvedNamespaceMap& resolvedNamespaces) override {
            // TODO SERVER-132557: enable timeseries views
            uassert(ErrorCodes::CommandNotSupportedOnView,
                    str::stream() << kStageName << " is not supported on views",
                    view.getNamespace().isEmpty());
        }

    private:
        const NamespaceString _nss;
    };

    DocumentSourcePersistedStats(const boost::intrusive_ptr<ExpressionContext>& expCtx,
                                 DocumentSourcePersistedStatsSpec spec)
        : DocumentSource(kStageName, expCtx), _spec(std::move(spec)) {}

    StageConstraints constraints(PipelineSplitState = PipelineSplitState::kUnsplit) const override {
        StageConstraints constraints{StreamType::kStreaming,
                                     PositionRequirement::kFirst,
                                     HostTypeRequirement::kTargetedShards,
                                     DiskUseRequirement::kNoDiskUse,
                                     FacetRequirement::kNotAllowed,
                                     TransactionRequirement::kNotAllowed,
                                     LookupRequirement::kNotAllowed,
                                     UnionRequirement::kNotAllowed};
        constraints.setConstraintsForNoInputSources();
        return constraints;
    }

    boost::optional<DistributedPlanLogic> distributedPlanLogic(
        const DistributedPlanContext*) override {
        return boost::none;
    }

    std::string_view getSourceName() const override {
        return kStageName;
    }

    static const Id& id;
    Id getId() const override {
        return id;
    }

    /**
     * Absorbs a subsequent $match, in order to avoid copying the entire contents of the sample
     * prior to filtering.
     */
    DocumentSourceContainer::iterator optimizeAt(DocumentSourceContainer::iterator it,
                                                 DocumentSourceContainer* container);

    void serializeToArray(std::vector<Value>& array,
                          const query_shape::SerializationOptions& opts =
                              query_shape::SerializationOptions{}) const override;

    void addVariableRefs(std::set<Variables::Id>*) const override {}

    static boost::intrusive_ptr<DocumentSource> createFromBson(
        BSONElement elem, const boost::intrusive_ptr<ExpressionContext>& expCtx);

private:
    friend boost::intrusive_ptr<exec::agg::Stage> mongo::documentSourcePersistedStatsToStageFn(
        const boost::intrusive_ptr<DocumentSource>& documentSource);

    Value serialize(const query_shape::SerializationOptions& opts =
                        query_shape::SerializationOptions{}) const override {
        MONGO_UNREACHABLE_TASSERT(13390201);  // Should call serializeToArray instead.
    }

    DocumentSourcePersistedStatsSpec _spec;
    // $persistedStats can push a match down into the sample loader
    boost::intrusive_ptr<DocumentSourceMatch> _absorbedMatch;
};

}  // namespace mongo
