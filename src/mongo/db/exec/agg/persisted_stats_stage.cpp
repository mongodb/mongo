// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/exec/agg/persisted_stats_stage.h"

#include "mongo/db/exec/agg/document_source_to_stage_registry.h"
#include "mongo/db/exec/matcher/matcher.h"
#include "mongo/db/pipeline/document_source_persisted_stats.h"
#include "mongo/db/query/compiler/ce/field_stats/field_stats_loader.h"
#include "mongo/db/query/compiler/ce/sampling/persistent_sample_loader.h"

namespace mongo {

boost::intrusive_ptr<exec::agg::Stage> documentSourcePersistedStatsToStageFn(
    const boost::intrusive_ptr<DocumentSource>& documentSource) {
    auto* ds = dynamic_cast<DocumentSourcePersistedStats*>(documentSource.get());
    tassert(13390203, "expected 'DocumentSourcePersistedStats' type", ds);
    return make_intrusive<exec::agg::PersistedStatsStage>(DocumentSourcePersistedStats::kStageName,
                                                          ds->getExpCtx(),
                                                          ds->_spec.getStatType(),
                                                          ds->_spec.getTargetedShard(),
                                                          ds->_absorbedMatch);
}

REGISTER_AGG_STAGE_MAPPING(persistedStats,
                           DocumentSourcePersistedStats::id,
                           documentSourcePersistedStatsToStageFn);
namespace exec::agg {

PersistedStatsStage::PersistedStatsStage(
    std::string_view stageName,
    const boost::intrusive_ptr<ExpressionContext>& expCtx,
    PersistedStatTypeEnum statType,
    boost::optional<std::string_view> targetedShard,
    const boost::intrusive_ptr<DocumentSourceMatch>& absorbedMatch)
    : Stage(stageName, expCtx),
      _statType(statType),
      _targetedShard(targetedShard ? boost::make_optional(std::string(*targetedShard))
                                   : boost::none),
      _absorbedMatch(absorbedMatch) {}

void PersistedStatsStage::loadDocs() {
    auto* opCtx = pExpCtx->getOperationContext();
    if (_targetedShard &&
        *_targetedShard != pExpCtx->getMongoProcessInterface()->getShardName(opCtx)) {
        return;
    }

    auto docs = [&] {
        switch (_statType) {
            case PersistedStatTypeEnum::kSamples:
                return ce::PersistentSampleLoader::loadRawPersistentSamplePages(
                    opCtx, pExpCtx->getNamespaceString());
            case PersistedStatTypeEnum::kFieldStats:
                return ce::loadRawFieldStatsDocs(opCtx, pExpCtx->getNamespaceString());
        }
        MONGO_UNREACHABLE_TASSERT(14049300);
    }();

    // If a shard doesn't have the collection, don't error, just ignore.
    if (docs.getStatus().code() == ErrorCodes::NamespaceNotFound && pExpCtx->getFromRouter()) {
        return;
    }

    _docs = uassertStatusOK(std::move(docs));

    // tag fieldStats docs with which shard they came from
    if (_statType == PersistedStatTypeEnum::kFieldStats) {
        const auto shardName = pExpCtx->getMongoProcessInterface()->getShardName(opCtx);
        if (!shardName.empty()) {
            for (auto& doc : _docs) {
                BSONObjBuilder builder;
                builder.appendElements(doc);
                builder.append("shardName", shardName);
                doc = builder.obj();
            }
        }
    }
}

GetNextResult PersistedStatsStage::doGetNext() {
    if (!_loaded) {
        loadDocs();
        _docsIter = _docs.begin();
        _loaded = true;
    }

    while (_docsIter != _docs.end()) {
        const BSONObj& doc = *_docsIter++;
        if (_absorbedMatch && !matcher::matchesBSON(_absorbedMatch->getMatchExpression(), doc)) {
            continue;
        }
        return Document(doc);
    }
    return GetNextResult::makeEOF();
}

}  // namespace exec::agg
}  // namespace mongo
