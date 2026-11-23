// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/query_stats/q_error_histogram_sink.h"

#include "mongo/db/operation_context.h"

namespace mongo::query_stats {
namespace {
// Declared here rather than through 'declareOpCtxDecoration' because the sink must be reachable
// both through an OperationContext and through a QueryLifespan a cursor retains. Extending the
// opCtx-only accessor with a second 'operator()' would make two subtly different lookups look
// interchangeable; one token behind two explicitly named getters keeps the distinction visible.
const auto kQErrorHistogramSinkDecoration = QueryLifespan::declareDecoration<QErrorHistogramSink>();
}  // namespace

QErrorHistogramSink& QErrorHistogramSink::get(OperationContext* opCtx) {
    return QueryLifespan::get(opCtx).decoration(kQErrorHistogramSinkDecoration);
}

QErrorHistogramSink& QErrorHistogramSink::get(QueryLifespan& lifespan) {
    return lifespan.decoration(kQErrorHistogramSinkDecoration);
}

boost::optional<QErrorHistograms> qErrorHistogramSnapshot(OperationContext* opCtx) {
    auto* lifespan = QueryLifespan::getIfExists(opCtx);
    return lifespan ? QErrorHistogramSink::get(*lifespan).snapshot() : boost::none;
}

boost::optional<QErrorHistograms> qErrorHistogramSnapshot(const QueryLifespan::Handle& lifespan) {
    return lifespan ? QErrorHistogramSink::get(*lifespan).snapshot() : boost::none;
}

}  // namespace mongo::query_stats
