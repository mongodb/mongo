// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/pipeline/document_source_internal_assert_data_assumptions.h"

#include "mongo/base/error_codes.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsontypes.h"
#include "mongo/db/exec/document_value/document.h"
#include "mongo/db/pipeline/lite_parsed_document_source.h"
#include "mongo/db/query/allowed_contexts.h"
#include "mongo/logv2/log.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/intrusive_counter.h"
#include "mongo/util/str.h"

#include <boost/smart_ptr/intrusive_ptr.hpp>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQuery

namespace mongo {

REGISTER_TEST_LITE_PARSED_DOCUMENT_SOURCE(_internalAssertDataAssumptions,
                                          InternalAssertDataAssumptionsLiteParsed::parse);

REGISTER_DOCUMENT_SOURCE_WITH_STAGE_PARAMS_DEFAULT(_internalAssertDataAssumptions,
                                                   DocumentSourceInternalAssertDataAssumptions,
                                                   InternalAssertDataAssumptionsStageParams);

ALLOCATE_DOCUMENT_SOURCE_ID(_internalAssertDataAssumptions,
                            DocumentSourceInternalAssertDataAssumptions::id);

constexpr std::string_view DocumentSourceInternalAssertDataAssumptions::kStageName;

boost::intrusive_ptr<DocumentSource> DocumentSourceInternalAssertDataAssumptions::createFromBson(
    BSONElement elem, const boost::intrusive_ptr<ExpressionContext>& expCtx) {

    uassert(9587700,
            str::stream() << kStageName << " must be specified as an object, got: " << elem,
            elem.type() == BSONType::object);

    BSONObj spec = elem.Obj();
    PathTypes pathTypes;
    uassert(ErrorCodes::FailedToParse,
            str::stream() << kStageName << " requires exactly the 'types' field",
            spec.nFields() == 1 && spec.hasField("types"));
    {
        auto typesElem = spec["types"];
        uassert(ErrorCodes::TypeMismatch,
                str::stream() << kStageName << " 'types' field must be an array",
                typesElem.type() == BSONType::array);
        for (const auto& entry : typesElem.Obj()) {
            uassert(ErrorCodes::TypeMismatch,
                    str::stream() << kStageName << " 'types' entries must be objects",
                    entry.type() == BSONType::object);
            auto assertion = entry.Obj();
            uassert(ErrorCodes::FailedToParse,
                    str::stream() << kStageName
                                  << " type assertions require exactly 'path' and 'bsonTypes'",
                    assertion.nFields() == 2 && assertion.hasField("path") &&
                        assertion.hasField("bsonTypes"));
            auto pathElem = assertion["path"];
            auto bsonTypesElem = assertion["bsonTypes"];
            uassert(ErrorCodes::TypeMismatch,
                    str::stream() << kStageName << " type assertion 'path' must be a string",
                    pathElem.type() == BSONType::string);
            uassert(ErrorCodes::TypeMismatch,
                    str::stream() << kStageName << " 'bsonTypes' must be an array",
                    bsonTypesElem.type() == BSONType::array);
            std::set<BSONType> allowedTypes;
            for (const auto& typeElem : bsonTypesElem.Obj()) {
                uassert(ErrorCodes::TypeMismatch,
                        str::stream() << kStageName << " 'bsonTypes' entries must be strings",
                        typeElem.type() == BSONType::string);
                allowedTypes.insert(typeFromName(typeElem.valueStringData()));
            }
            // Auto-inserted assertions may contain paths rejected during parsing.
            try {
                uassert(ErrorCodes::FailedToParse,
                        str::stream() << kStageName << " duplicate type assertion for path '"
                                      << pathElem.String() << "'",
                        pathTypes.emplace(FieldPath(pathElem.String()), std::move(allowedTypes))
                            .second);
            } catch (const DBException& ex) {
                if (ex.code() != 16410 && ex.code() != 16411 && ex.code() != 16412) {
                    throw;
                }
                LOGV2_DEBUG(9587703,
                            3,
                            "Skipping invalid field path in $_internalAssertDataAssumptions",
                            "path"_attr = pathElem.String(),
                            "error"_attr = ex.toString());
            }
        }
    }

    return create(expCtx, std::move(pathTypes));
}

boost::intrusive_ptr<DocumentSourceInternalAssertDataAssumptions>
DocumentSourceInternalAssertDataAssumptions::create(
    const boost::intrusive_ptr<ExpressionContext>& expCtx, PathTypes pathTypes) {
    return make_intrusive<DocumentSourceInternalAssertDataAssumptions>(expCtx,
                                                                       std::move(pathTypes));
}

DepsTracker::State DocumentSourceInternalAssertDataAssumptions::getDependencies(
    DepsTracker* deps) const {
    return DepsTracker::State::SEE_NEXT;
}

DocumentSourceInternalAssertDataAssumptions::DocumentSourceInternalAssertDataAssumptions(
    const boost::intrusive_ptr<ExpressionContext>& expCtx, PathTypes pathTypes)
    : DocumentSource(kStageName, expCtx), _pathTypes(std::move(pathTypes)) {}


Value DocumentSourceInternalAssertDataAssumptions::serialize(
    const query_shape::SerializationOptions& opts) const {
    MutableDocument spec;
    std::vector<Value> types;
    types.reserve(_pathTypes.size());
    for (const auto& [path, allowedTypes] : _pathTypes) {
        std::vector<Value> bsonTypes;
        bsonTypes.reserve(allowedTypes.size());
        for (auto type : allowedTypes) {
            bsonTypes.emplace_back(std::string_view{typeName(type)});
        }
        types.emplace_back(
            DOC("path" << opts.serializeFieldPath(path) << "bsonTypes" << std::move(bsonTypes)));
    }
    spec["types"] = Value(std::move(types));
    return Value(DOC(getSourceName() << spec.freeze()));
}

}  // namespace mongo
