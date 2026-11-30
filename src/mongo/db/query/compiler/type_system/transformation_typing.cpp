// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/type_system/transformation_typing.h"

#include "mongo/util/assert_util.h"

namespace mongo::pipeline::type_system::transformation {
using document_transformation::ModifiedPrefixPolicy;

Type getTransformedPrefixType(Type priorType, ModifiedPrefixPolicy policy) {
    if (policy == ModifiedPrefixPolicy::kNotSupported) {
        return Type::any();
    }
    if (policy == ModifiedPrefixPolicy::kEnsureObjects) {
        return Type::someObject();
    }

    Type kept = Type::never();
    if (priorType.hasType(BSONType::object)) {
        kept = Type::someObject();
    }
    if (priorType.hasType(BSONType::array)) {
        kept = unionType(std::move(kept), Type::someArray());
    }
    Type scalars = intersectType(std::move(priorType), Type::anyScalar());
    switch (policy) {
        case ModifiedPrefixPolicy::kPreserveArraysAndScalars:
            return unionType(std::move(kept), std::move(scalars));
        case ModifiedPrefixPolicy::kPreserveArraysAndOmitScalars:
            return scalars.isNever() ? std::move(kept)
                                     : unionType(std::move(kept), Type::missing());
        case ModifiedPrefixPolicy::kPreserveArraysAndCreateObjects:
            return scalars.isNever() ? std::move(kept)
                                     : unionType(std::move(kept), Type::someObject());
        default:
            MONGO_UNREACHABLE_TASSERT(13796301);
    }
}

}  // namespace mongo::pipeline::type_system::transformation
