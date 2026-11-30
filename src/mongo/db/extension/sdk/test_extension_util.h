// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/base/error_codes.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsontypes.h"
#include "mongo/db/extension/sdk/assert_util.h"
#include "mongo/util/modules.h"

#include <algorithm>
#include <initializer_list>
#include <string>
#include <string_view>

#include <boost/optional/optional.hpp>
#include <fmt/format.h>

namespace mongo::extension::sdk {
/**
 * Helper function to assert that the input BSON for an aggregation stage has a 'stageName' object
 * field.
 */
inline mongo::BSONObj validateStageDefinition(mongo::BSONObj stageBson,
                                              const std::string& stageName,
                                              bool checkEmpty = false) {
    sdk_uassert(11165100,
                fmt::format("Failed to parse {}, expected object", stageName),
                stageBson.hasField(stageName) && stageBson.getField(stageName).isABSONObj());
    if (checkEmpty) {
        sdk_uassert(11165101,
                    stageName + " stage definition must be an empty object",
                    stageBson.getField(stageName).Obj().isEmpty());
    }
    return stageBson[stageName].Obj();
}

/**
 * Asserts that 'elem' has type 'expectedType'. 'path' prefixes the field name in the error message.
 */
inline void uassertFieldType(const mongo::BSONElement& elem,
                             std::string_view path,
                             mongo::BSONType expectedType) {
    sdk_uassert(mongo::ErrorCodes::TypeMismatch,
                fmt::format("BSON field '{}.{}' is the wrong type '{}', expected type '{}'",
                            path,
                            elem.fieldNameStringData(),
                            mongo::typeName(elem.type()),
                            mongo::typeName(expectedType)),
                elem.type() == expectedType);
}

/**
 * Returns the 'field' of 'obj', or EOO if it is absent, null, or undefined. Asserts that the field
 * has type 'expectedType' and is not repeated.
 */
inline mongo::BSONElement findField(const mongo::BSONObj& obj,
                                    std::string_view path,
                                    std::string_view field,
                                    mongo::BSONType expectedType) {
    mongo::BSONElement found;
    for (const auto& elem : obj) {
        if (elem.fieldNameStringData() != field || elem.isNull() ||
            elem.type() == mongo::BSONType::undefined) {
            continue;
        }
        uassertFieldType(elem, path, expectedType);
        sdk_uassert(mongo::ErrorCodes::IDLDuplicateField,
                    fmt::format("BSON field '{}.{}' is a duplicate field", path, field),
                    found.eoo());
        found = elem;
    }
    return found;
}

/**
 * Like findField(), but asserts that the field is present and not null or undefined.
 */
inline mongo::BSONElement requiredField(const mongo::BSONObj& obj,
                                        std::string_view path,
                                        std::string_view field,
                                        mongo::BSONType expectedType) {
    auto elem = findField(obj, path, field, expectedType);
    sdk_uassert(mongo::ErrorCodes::IDLFailedToParse,
                fmt::format("BSON field '{}.{}' is missing but a required field", path, field),
                !elem.eoo());
    return elem;
}

/**
 * Returns the string value of 'field' in 'obj', or boost::none if it is absent, null, or undefined.
 */
inline boost::optional<std::string> optionalStringField(const mongo::BSONObj& obj,
                                                        std::string_view path,
                                                        std::string_view field) {
    auto elem = findField(obj, path, field, mongo::BSONType::string);
    if (elem.eoo()) {
        return boost::none;
    }
    return elem.str();
}

/**
 * Asserts that every field of 'obj' is one of 'knownFields'.
 */
inline void uassertKnownFields(const mongo::BSONObj& obj,
                               std::string_view path,
                               std::initializer_list<std::string_view> knownFields,
                               bool (*isAllowedExtraField)(std::string_view) = nullptr) {
    for (const auto& elem : obj) {
        const std::string_view fieldName = elem.fieldNameStringData();
        sdk_uassert(mongo::ErrorCodes::IDLUnknownField,
                    fmt::format("BSON field '{}.{}' is an unknown field.", path, fieldName),
                    std::find(knownFields.begin(), knownFields.end(), fieldName) !=
                            knownFields.end() ||
                        (isAllowedExtraField && isAllowedExtraField(fieldName)));
    }
}
}  // namespace mongo::extension::sdk
