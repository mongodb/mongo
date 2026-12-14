// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/exec/agg/stage.h"
#include "mongo/db/pipeline/document_source_match.h"
#include "mongo/db/pipeline/document_source_persisted_stats_gen.h"
#include "mongo/db/pipeline/expression_context.h"

#include <string>
#include <string_view>
#include <vector>

#include <boost/smart_ptr/intrusive_ptr.hpp>

namespace mongo::exec::agg {
class PersistedStatsStage final : public Stage {
public:
    PersistedStatsStage(std::string_view stageName,
                        const boost::intrusive_ptr<ExpressionContext>& expCtx,
                        PersistedStatTypeEnum statType,
                        boost::optional<std::string_view> targetedShard,
                        const boost::intrusive_ptr<DocumentSourceMatch>& absorbedMatch);

private:
    GetNextResult doGetNext() override;

    void loadPages();

    PersistedStatTypeEnum _statType;
    // if running on a sharded cluster, which shard to target
    boost::optional<std::string> _targetedShard;
    // $persistedStats can push a match down to avoid copying all of the stats data
    boost::intrusive_ptr<DocumentSourceMatch> _absorbedMatch;
    // result set
    std::vector<BSONObj> _pages;
    // iterator over result set
    std::vector<BSONObj>::iterator _pagesIter;
    bool _loaded = false;
};

}  // namespace mongo::exec::agg

