// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/stage_builder/sbe/type_signature.h"

namespace mongo::stage_builder {

std::string TypeSignature::debugString() const {
    if (*this == kAnyType) {
        return "kAnyType";
    }
    if (*this == kAnyScalarType) {
        return "kAnyScalarType";
    }

    return std::bitset<sizeof(MaskType) * 8>(typesMask).to_string();
}

bool TypeSignature::canCompareWith(TypeSignature other) const {
    auto lhsTypes = getBSONTypesFromSignature(*this);
    auto rhsTypes = getBSONTypesFromSignature(other);
    for (auto& lhsTag : lhsTypes) {
        if (lhsTag == sbe::value::TypeTags::Nothing) {
            return false;
        }
        for (auto& rhsTag : rhsTypes) {
            if (rhsTag == sbe::value::TypeTags::Nothing ||
                (lhsTag != rhsTag &&
                 !(sbe::value::isNumber(lhsTag) && sbe::value::isNumber(rhsTag)) &&
                 !(sbe::value::isStringOrSymbol(lhsTag) && sbe::value::isStringOrSymbol(rhsTag)))) {
                return false;
            }
        }
    }
    return true;
}

// Return the set of SBE types encoded in the provided signature.
std::vector<sbe::value::TypeTags> getBSONTypesFromSignature(TypeSignature signature) {
    signature = signature.intersect(TypeSignature::kAnyBSONType);
    std::vector<sbe::value::TypeTags> tags;
    for (size_t i = 0; i < sizeof(TypeSignature::typesMask) * 8; i++) {
        auto tag = static_cast<sbe::value::TypeTags>(i);
        if (getTypeSignature(tag).isSubset(signature)) {
            tags.push_back(tag);
        }
    }
    return tags;
}

}  // namespace mongo::stage_builder
