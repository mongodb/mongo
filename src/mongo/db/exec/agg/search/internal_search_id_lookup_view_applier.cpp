// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/exec/agg/search/internal_search_id_lookup_view_applier.h"

#include "mongo/db/change_stream_metrics_util.h"
#include "mongo/db/exec/agg/pipeline_builder.h"
#include "mongo/db/pipeline/document_source_match.h"
#include "mongo/db/pipeline/document_source_queue.h"
#include "mongo/db/pipeline/document_source_single_document_transformation.h"
#include "mongo/db/pipeline/pipeline_factory.h"
#include "mongo/otel/metrics/metric_names.h"
#include "mongo/otel/metrics/metrics_service.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/duration.h"
#include "mongo/util/timer.h"

#include <algorithm>
#include <array>
#include <string_view>

namespace mongo::exec::agg {
namespace {

/**
 * Counts documents passed through a view by InternalSearchIdLookUpViewApplier::apply(). Reported in
 * serverStatus as search.idLookup.view.applied.
 */
otel::metrics::Counter<int64_t>& viewAppliedCounter = []() -> otel::metrics::Counter<int64_t>& {
    otel::metrics::CounterOptions opts{};
    opts.serverStatusOptions = otel::metrics::ServerStatusOptions{
        .dottedPath = "search.idLookup.view.applied",
        .role = ClusterRole{ClusterRole::None},
    };
    return otel::metrics::MetricsService::instance().createInt64Counter(
        otel::metrics::MetricNames::kSearchIdLookupViewApplied,
        "Number of documents that $_internalSearchIdLookup passed through a view after looking "
        "them up.",
        otel::metrics::MetricUnit::kEvents,
        opts);
}();

/**
 * Records the time that InternalSearchIdLookUpViewApplier::apply() takes for each document, in
 * microseconds. Reported in serverStatus as search.idLookup.view.latencyMicros. Uses the same
 * bucket boundaries as search.idLookup.sbe.latencyMicros, so the two histograms can be added to
 * get the total time to look up a document and pass it through a view.
 */
otel::metrics::Histogram<int64_t>& viewLatencyHistogram = change_stream::createUpdateLookupLatency(
    otel::metrics::MetricNames::kSearchIdLookupViewLatency, "search.idLookup.view.latencyMicros");

/**
 * Names of the stages that parse to a $match or a single-document transformation. make() returns
 * nullptr for views with any other stage name without parsing them, because the local-read
 * executor parses the view again for every lookup.
 */
constexpr std::array<std::string_view, 8> kPerDocumentStageNames{"$match",
                                                                 "$addFields",
                                                                 "$set",
                                                                 "$project",
                                                                 "$unset",
                                                                 "$replaceRoot",
                                                                 "$replaceWith",
                                                                 "$setMetadata"};

bool hasPerDocumentStageName(const BSONObj& stageSpec) {
    const auto name = stageSpec.firstElementFieldNameStringData();
    return std::find(kPerDocumentStageNames.begin(), kPerDocumentStageNames.end(), name) !=
        kPerDocumentStageNames.end();
}

/**
 * Accepts stateless stages with at most one output per input. Excludes $text matches because they
 * require a text index scan.
 */
bool isPerDocumentStage(const DocumentSource& source) {
    if (source.isInstanceOf<DocumentSourceMatch>()) {
        return !static_cast<const DocumentSourceMatch&>(source).isTextQuery();
    }
    return source.isInstanceOf<DocumentSourceSingleDocumentTransformation>();
}

}  // namespace

std::unique_ptr<InternalSearchIdLookUpViewApplier> InternalSearchIdLookUpViewApplier::make(
    const boost::intrusive_ptr<ExpressionContext>& expCtx,
    const std::vector<BSONObj>& viewPipeline) {
    tassert(13970801, "expected a non-empty view pipeline", !viewPipeline.empty());

    // Reject unsupported stage names, including mongot stages, before parsing, so that those views
    // are parsed only by the local-read executor.
    if (!std::all_of(viewPipeline.begin(), viewPipeline.end(), hasPerDocumentStageName)) {
        return nullptr;
    }

    // Same options as InternalSearchIdLookUpLocalReadExecutor uses for the view.
    pipeline_factory::MakePipelineOptions pipelineOpts;
    pipelineOpts.attachCursorSource = false;
    pipelineOpts.desugar = true;
    auto pipeline = pipeline_factory::makePipeline(viewPipeline, expCtx, pipelineOpts);

    // Validate after desugaring and optimization to include any generated stages.
    const auto& sources = pipeline->getSources();
    if (!std::all_of(sources.begin(), sources.end(), [](const auto& source) {
            return isPerDocumentStage(*source);
        })) {
        return nullptr;
    }

    // apply() pushes each base document into this queue. Add it after validation and
    // optimization, then freeze the pipeline so that buildPipeline() accepts it.
    pipeline->addInitialSource(DocumentSourceQueue::create(expCtx));
    pipeline->freeze();

    return std::unique_ptr<InternalSearchIdLookUpViewApplier>(
        new InternalSearchIdLookUpViewApplier(std::move(pipeline)));
}

InternalSearchIdLookUpViewApplier::InternalSearchIdLookUpViewApplier(
    std::unique_ptr<mongo::Pipeline> viewPipeline)
    : _viewPipeline(std::move(viewPipeline)) {}

boost::optional<Document> InternalSearchIdLookUpViewApplier::apply(Document base) {
    // The time includes building the view stages on the first call after each dispose(). The
    // local-read executor's latency includes parsing the view, so this keeps the two comparable.
    Timer timer;

    if (!_execPipeline) {
        // buildPipeline() disposes the stages it already built if building a later stage throws.
        auto execPipeline = buildPipeline(*_viewPipeline);
        auto* queue = dynamic_cast<QueueStage*>(execPipeline->getStages().front().get());
        tassert(13970802, "expected the view pipeline to start with a queue stage", queue);
        _execPipeline = std::move(execPipeline);
        _queue = queue;
        ++_executableStagesBuilt;
    }

    viewAppliedCounter.add(1);
    _queue->emplace_back(GetNextResult(std::move(base)));
    // One getNext() is enough: every view stage outputs at most one document per input document.
    // If a view $match drops the document, it pulls again from the queue, which then returns EOF.
    auto result = _execPipeline->getNext();
    tassert(13970803, "view stages must consume each input document", _queue->empty());
    viewLatencyHistogram.record(durationCount<Microseconds>(timer.elapsed()));
    return result;
}

void InternalSearchIdLookUpViewApplier::dispose() {
    // The exec::agg::Pipeline destructor disposes the stages.
    _queue = nullptr;
    _execPipeline.reset();
}

}  // namespace mongo::exec::agg
