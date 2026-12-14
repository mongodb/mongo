// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/pipeline/document_source_persisted_stats.h"

namespace mongo {

REGISTER_LITE_PARSED_DOCUMENT_SOURCE_WITH_FEATURE_FLAG(
    persistedStats,
    DocumentSourcePersistedStats::LiteParsed::parse,
    AllowedWithApiStrict::kNeverInVersion1,
    &feature_flags::gFeatureFlagPersistentStats);

REGISTER_DOCUMENT_SOURCE_WITH_STAGE_PARAMS_DEFAULT(persistedStats,
                                                   DocumentSourcePersistedStats,
                                                   PersistedStatsStageParams);

ALLOCATE_DOCUMENT_SOURCE_ID(persistedStats, DocumentSourcePersistedStats::id)

std::unique_ptr<DocumentSourcePersistedStats::LiteParsed>
DocumentSourcePersistedStats::LiteParsed::parse(const NamespaceString& nss,
                                                const BSONElement& specElem,
                                                const LiteParserOptions&) {
    uassert(ErrorCodes::FailedToParse,
            str::stream() << kStageName << " must take a nested object but found: " << specElem,
            specElem.type() == BSONType::object);
    return std::make_unique<LiteParsed>(specElem, nss);
}

void DocumentSourcePersistedStats::LiteParsed::validate(const OperationContext* opCtx) const {
    // Stage registration only checks that the flag can be enabled, not that the current FCV
    // enables it, so check the FCV here.
    uassert(ErrorCodes::QueryFeatureNotAllowed,
            str::stream() << kStageName << " requires featureFlagPersistentStats to be enabled",
            feature_flags::gFeatureFlagPersistentStats.isEnabled(
                VersionContext::getDecoration(opCtx),
                serverGlobalParams.featureCompatibility.acquireFCVSnapshot()));
}
boost::intrusive_ptr<DocumentSource> DocumentSourcePersistedStats::createFromBson(
    BSONElement specElem, const boost::intrusive_ptr<ExpressionContext>& expCtx) {
    uassert(ErrorCodes::FailedToParse,
            str::stream() << kStageName << " must take a nested object but found: " << specElem,
            specElem.type() == BSONType::object);
    auto spec = DocumentSourcePersistedStatsSpec::parse(specElem.embeddedObject(),
                                                        IDLParserContext(kStageName));

    // TODO SERVER-140493: support field stats mode
    uassert(ErrorCodes::NotImplemented,
            str::stream() << kStageName
                          << " does not yet support statType 'fieldStats', use 'samples'",
            spec.getStatType() == PersistedStatTypeEnum::kSamples);

    if (spec.getStatType() == PersistedStatTypeEnum::kSamples && expCtx->getInRouter()) {
        uassert(ErrorCodes::InvalidOptions,
                str::stream() << kStageName << " requires 'targetedShard' when run through mongos",
                spec.getTargetedShard().has_value());
    }

    return make_intrusive<DocumentSourcePersistedStats>(expCtx, std::move(spec));
}

void DocumentSourcePersistedStats::serializeToArray(
    std::vector<Value>& array, const query_shape::SerializationOptions& opts) const {
    if (opts.isSerializingForExplain()) {
        tassert(13390202,
                "$persistedStats is not equipped to serialize in explain mode with redaction on",
                opts.isDefaultSerialization());
        // fold absorbed match into stage spec so pushdown is visible
        MutableDocument spec{Document{_spec.toBSON()}};
        if (_absorbedMatch) {
            spec.setField("match", Value{_absorbedMatch->getQuery()});
        }
        array.push_back(Value{Document{{kStageName, spec.freezeToValue()}}});
    } else {
        // cannot serialize match field inside stage bc of IDL, so add as separate stage
        array.push_back(Value{Document{{kStageName, _spec.toBSON(opts)}}});
        if (_absorbedMatch) {
            _absorbedMatch->serializeToArray(array, opts);
        }
    }
}

DocumentSourceContainer::iterator DocumentSourcePersistedStats::optimizeAt(
    DocumentSourceContainer::iterator it, DocumentSourceContainer* container) {
    auto itrToNext = std::next(it);
    if (itrToNext == container->end()) {
        return itrToNext;
    }

    auto subsequentMatch = dynamic_cast<DocumentSourceMatch*>(itrToNext->get());
    if (!subsequentMatch) {
        return itrToNext;
    }

    if (_absorbedMatch) {
        _absorbedMatch->joinMatchWith(subsequentMatch, MatchExpression::MatchType::AND);
    } else {
        _absorbedMatch = subsequentMatch;
    }
    container->erase(itrToNext);
    return it;
}
}  // namespace mongo
