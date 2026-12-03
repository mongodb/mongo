// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/bson/bsonobj.h"
#include "mongo/db/exec/agg/batched_enrichment_stage.h"
#include "mongo/db/exec/agg/search/internal_search_id_lookup_view_applier.h"
#include "mongo/db/exec/document_value/document.h"
#include "mongo/db/exec/plan_stats.h"
#include "mongo/db/exec/single_doc_lookup/scoped_batched_lookup.h"
#include "mongo/db/exec/single_doc_lookup/single_document_lookup_executor.h"
#include "mongo/db/pipeline/pipeline.h"
#include "mongo/db/pipeline/search/document_source_internal_search_id_lookup.h"
#include "mongo/db/pipeline/search/document_source_internal_search_id_lookup_gen.h"
#include "mongo/db/query/plan_summary_stats.h"
#include "mongo/db/query/query_shape/serialization_options.h"
#include "mongo/util/modules.h"

#include <memory>
#include <string_view>
#include <vector>

#include <boost/optional/optional.hpp>
#include <boost/smart_ptr/intrusive_ptr.hpp>

namespace mongo::exec::agg {

/**
 * Execution stage for $search / $vectorSearch '$_internalSearchIdLookup'. For each _id emitted by
 * mongot it resolves the local document and forwards it (carrying the search-score metadata),
 * dropping results whose _id no longer resolves or that are orphans, and honouring the spec's
 * 'limit'.
 *
 * Built on BatchedEnrichmentStage: results are buffered and resolved in batches inside a single
 * resource scope, so the lookup executor never holds catalog state across upstream getNext() calls.
 * Uses 'searchIdLookupMaxBatchSize' for SBE lookups and a batch size of one for local reads.
 *
 * The view applier, if provided, applies the view to each found document. Otherwise the local-read
 * executor applies it within each lookup.
 */
class InternalSearchIdLookUpStage final : public BatchedEnrichmentStage {
public:
    using SearchIdLookupMetrics = DocumentSourceInternalSearchIdLookUp::SearchIdLookupMetrics;

    InternalSearchIdLookUpStage(
        std::string_view stageName,
        DocumentSourceIdLookupSpec spec,
        const boost::intrusive_ptr<ExpressionContext>& expCtx,
        const boost::intrusive_ptr<DSInternalSearchIdLookUpCatalogResourceHandle>&
            catalogResourceHandle,
        const std::shared_ptr<SearchIdLookupMetrics>& searchIdLookupMetrics,
        std::unique_ptr<SingleDocumentLookupExecutor> lookupExecutor,
        Limits limits,
        std::unique_ptr<InternalSearchIdLookUpViewApplier> viewApplier = nullptr,
        BatchedEnrichmentStatsRecorder batchStatsRecorder =
            BatchedEnrichmentStatsRecorder::makeSearchIdLookupRecorder());

    const SpecificStats* getSpecificStats() const override {
        return &_stats;
    }

    Document getExplainOutput(const query_shape::SerializationOptions& opts =
                                  query_shape::SerializationOptions{}) const override;

    /**
     * Test-only accessor for the single-document lookup executor held by this stage, so wiring
     * tests can assert the concrete strategy installed by the stage factory via dynamic_cast.
     */
    const SingleDocumentLookupExecutor* getLookupExecutor_forTest() const {
        return _lookupExecutor.get();
    }

    /**
     * Returns the view applier for tests, or nullptr if absent.
     */
    const InternalSearchIdLookUpViewApplier* getViewApplier_forTest() const {
        return _viewApplier.get();
    }

private:
    /**
     * beginBatch() opens the lookup scope. closeBatch() closes the lookup scope, which releases
     * catalog state, and disposes the view applier's executable stages.
     */
    void beginBatch() override;
    void closeBatch() noexcept override;

    /**
     * Re-points this operation's OpDebug at the stage's idLookup metrics on each getMore. OpDebug
     * is per-command and reset on each getMore, so pointing happens here (once per getMore) plus
     * once at construction to cover the first batch, rather than on every enrich sub-batch.
     */
    void reattachToOperationContext(OperationContext* opCtx) override;

    /**
     * Points 'opCtx''s OpDebug at this stage's idLookup metrics so explain / profiler can report
     * them, unless already set. A no-op if 'opCtx' is null.
     */
    void registerMetricsOnOpDebug(OperationContext* opCtx);

    /**
     * Resolves one buffered search result to its local document (with search-score metadata carried
     * over), or boost::none to drop it (missing _id, no local document, or an orphan).
     */
    boost::optional<Document> enrich(Document event) override;

    /**
     * Remaining documents allowed by the spec's 'limit' (limit minus what has been returned; 0 or
     * unset limit means no cap). 0 stops emitting even though mongot may still have results, and a
     * positive value caps the next fill so a batch never advances mongot past what the limit needs.
     */
    boost::optional<size_t> remainingDocumentsToEmit() const override;

    /**
     * Opens the non-ticketed interval for post-search in-memory work once the search source is
     * exhausted, so time in subsequent stages (e.g. $sort, $group) is attributed correctly.
     */
    void onExhausted() override;

    const std::string _stageName;
    const DocumentSourceIdLookupSpec _spec;

    // Handle on catalog state that can be acquired and released during a lookup. Also contains the
    // collection needed for execution.
    boost::intrusive_ptr<DSInternalSearchIdLookUpCatalogResourceHandle> _catalogResourceHandle;

    std::shared_ptr<SearchIdLookupMetrics> _searchIdLookupMetrics;
    DocumentSourceIdLookupStats _stats;

    // Lookup strategy enrich() drives for every _id (never null): SBE with local-read fallback,
    // or local-read alone, chosen by buildIdLookupExecutor().
    std::unique_ptr<SingleDocumentLookupExecutor> _lookupExecutor;

    // The active per-batch resource scope, present only while a batch is being enriched.
    boost::optional<ScopedBatchedLookup> _batch;

    // Applies the view after lookup. Null if no applier is needed or local reads apply the view.
    // Its executable stages reference the current operation, so closeBatch() destroys them at the
    // end of each sub-batch, before the OperationContext can change.
    std::unique_ptr<InternalSearchIdLookUpViewApplier> _viewApplier;
};

/**
 * Returns SBE with a local-read fallback when featureFlagSearchOptimizedIdLookup is on and
 * 'viewPipeline' is unset. Otherwise returns the local-read executor, which also applies the view.
 * The stage attaches its explain stats sink through the executor interface.
 */
std::unique_ptr<SingleDocumentLookupExecutor> buildIdLookupExecutor(
    const boost::intrusive_ptr<ExpressionContext>& expCtx,
    const boost::intrusive_ptr<DSInternalSearchIdLookUpCatalogResourceHandle>&
        catalogResourceHandle,
    boost::optional<std::vector<BSONObj>> viewPipeline);

}  // namespace mongo::exec::agg
