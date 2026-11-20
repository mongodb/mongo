// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/exec/document_value/value.h"
#include "mongo/db/pipeline/document_source.h"
#include "mongo/db/pipeline/document_source_internal_read_container_gen.h"
#include "mongo/db/pipeline/expression_context.h"
#include "mongo/db/pipeline/lite_parsed_document_source.h"
#include "mongo/db/pipeline/stage_constraints.h"
#include "mongo/db/pipeline/variables.h"
#include "mongo/db/query/query_shape/serialization_options.h"
#include "mongo/util/modules.h"

#include <memory>
#include <set>
#include <string_view>

#include <boost/none.hpp>
#include <boost/optional/optional.hpp>
#include <boost/smart_ptr/intrusive_ptr.hpp>

namespace mongo {
using namespace std::literals::string_view_literals;

DECLARE_STAGE_PARAMS_DERIVED_DEFAULT(InternalReadContainer);

class InternalReadContainerLiteParsed final
    : public LiteParsedDocumentSourceInternal<InternalReadContainerLiteParsed> {
public:
    InternalReadContainerLiteParsed(const BSONElement& originalBson)
        : LiteParsedDocumentSourceInternal<InternalReadContainerLiteParsed>(originalBson) {}

    static std::unique_ptr<InternalReadContainerLiteParsed> parse(
        const NamespaceString& nss, const BSONElement& spec, const LiteParserOptions& options) {
        return std::make_unique<InternalReadContainerLiteParsed>(spec);
    }

    std::unique_ptr<StageParams> getStageParams() const final {
        return std::make_unique<InternalReadContainerStageParams>(_originalBson);
    }

    bool isInitialSource() const final {
        return true;
    }

    /**
     * Validate the stage can run with the system configuration.
     */
    void validate(const OperationContext* opCtx) const final;
};

/**
 * DocumentSource for the internal-only aggregation stage
 *
 *   {$_internalReadContainer: {ident: "<ident>"}}
 *
 * Responsible for parsing the stage input and enforcing authorization. The stage's behavior and
 * output format are described on `exec::agg::InternalReadContainerStage`, which does the work.
 */
class DocumentSourceInternalReadContainer final : public DocumentSource {
public:
    static constexpr std::string_view kStageName = "$_internalReadContainer"sv;

    DocumentSourceInternalReadContainer(const boost::intrusive_ptr<ExpressionContext>& pExpCtx,
                                        DocumentSourceInternalReadContainerSpec spec);

    std::string_view getSourceName() const final;

    static const Id& id;

    Id getId() const override {
        return id;
    }

    void addVariableRefs(std::set<Variables::Id>* refs) const final {}

    Value serialize(const query_shape::SerializationOptions& opts =
                        query_shape::SerializationOptions{}) const final;

    StageConstraints constraints(PipelineSplitState pipeState) const final {
        StageConstraints constraints{StreamType::kStreaming,
                                     PositionRequirement::kFirst,
                                     HostTypeRequirement::kReceivingHostOnly,
                                     DiskUseRequirement::kNoDiskUse,
                                     FacetRequirement::kNotAllowed,
                                     TransactionRequirement::kNotAllowed,
                                     LookupRequirement::kNotAllowed,
                                     UnionRequirement::kNotAllowed};
        constraints.isIndependentOfAnyCollection = true;
        constraints.setConstraintsForNoInputSources();
        return constraints;
    }

    boost::optional<DistributedPlanLogic> distributedPlanLogic(
        const DistributedPlanContext* ctx) final {
        return boost::none;
    }

    static boost::intrusive_ptr<DocumentSource> createFromBson(
        BSONElement elem, const boost::intrusive_ptr<ExpressionContext>& pExpCtx);

    const DocumentSourceInternalReadContainerSpec& getSpec() const {
        return _spec;
    }

private:
    DocumentSourceInternalReadContainerSpec _spec;
};
}  // namespace mongo
