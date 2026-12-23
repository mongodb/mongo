// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0
#include "mongo/db/exec/agg/internal_assert_data_assumptions_stage.h"

#include "mongo/db/exec/agg/document_source_to_stage_registry.h"
#include "mongo/db/pipeline/document_source.h"
#include "mongo/db/pipeline/document_source_internal_assert_data_assumptions.h"
#include "mongo/util/intrusive_counter.h"
#include "mongo/util/str.h"

#include <vector>

#include <boost/smart_ptr/intrusive_ptr.hpp>

namespace mongo {

boost::intrusive_ptr<exec::agg::Stage> documentSourceInternalAssertDataAssumptionsToStageFn(
    const boost::intrusive_ptr<DocumentSource>& documentSource) {
    auto* dsInternalAssertDataAssumptions =
        dynamic_cast<DocumentSourceInternalAssertDataAssumptions*>(documentSource.get());

    tassert(12508301,
            "expected 'DocumentSourceInternalAssertDataAssumptions' type",
            dsInternalAssertDataAssumptions);

    return make_intrusive<exec::agg::InternalAssertDataAssumptionsStage>(
        dsInternalAssertDataAssumptions->kStageName,
        dsInternalAssertDataAssumptions->getExpCtx(),
        dsInternalAssertDataAssumptions->getPathTypes());
}

namespace exec::agg {

REGISTER_AGG_STAGE_MAPPING(internalAssertDataAssumptionsStage,
                           DocumentSourceInternalAssertDataAssumptions::id,
                           documentSourceInternalAssertDataAssumptionsToStageFn);

InternalAssertDataAssumptionsStage::InternalAssertDataAssumptionsStage(
    std::string_view stageName,
    const boost::intrusive_ptr<ExpressionContext>& expCtx,
    DocumentSourceInternalAssertDataAssumptions::PathTypes pathTypes)
    : Stage(stageName, expCtx), _pathTypes(std::move(pathTypes)) {}

GetNextResult InternalAssertDataAssumptionsStage::doGetNext() {
    auto nextResult = pSource->getNext();

    if (!nextResult.isAdvanced()) {
        return nextResult;
    }

    const Document& doc = nextResult.getDocument();

    for (const auto& [fieldPath, allowedTypes] : _pathTypes) {
        auto value = doc.getNestedField(fieldPath);
        if (!value.missing() && !allowedTypes.contains(value.getType())) {
            std::vector<Value> expectedTypes;
            for (auto type : allowedTypes) {
                expectedTypes.emplace_back(std::string_view{typeName(type)});
            }
            uasserted(14170401,
                      str::stream()
                          << "Dependency graph type validation failed: field '"
                          << fieldPath.fullPath() << "' has BSON type " << typeName(value.getType())
                          << " but canPathBeArray() and getPathType() allowed "
                          << Value(std::move(expectedTypes)).toString()
                          << ". Document: " << doc.toString()
                          << ". This indicates a bug in the dependency graph analysis.");
        }
    }

    return nextResult;
}

}  // namespace exec::agg
}  // namespace mongo
