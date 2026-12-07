// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/exec/agg/persisted_stats_stage.h"

#include "mongo/db/exec/agg/document_source_to_stage_registry.h"
#include "mongo/db/exec/matcher/matcher.h"
#include "mongo/db/pipeline/document_source_persisted_stats.h"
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

GetNextResult PersistedStatsStage::doGetNext() {
    if (!_loaded) {
        _pages = uassertStatusOK(ce::loadRawPersistentSamplePages(pExpCtx->getOperationContext(),
                                                                  pExpCtx->getNamespaceString()));
        _pagesIter = _pages.begin();
        _loaded = true;
    }

    while (_pagesIter != _pages.end()) {
        const BSONObj& page = *_pagesIter++;
        if (_absorbedMatch && !matcher::matchesBSON(_absorbedMatch->getMatchExpression(), page)) {
            continue;
        }
        return Document(page);
    }
    return GetNextResult::makeEOF();
}

}  // namespace exec::agg
}  // namespace mongo
