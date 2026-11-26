// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/query/compiler/dependency_analysis/document_transformation.h"
#include "mongo/db/query/compiler/type_system/type.h"


namespace mongo::pipeline::type_system::transformation {

/**
 * Returns the type of a prefix after a modification below it under the 'policy', given the prefix
 * type 'priorType' from before. Applying several modifications below the same prefix is applying
 * this in turn, once per modification.
 */
Type getTransformedPrefixType(Type priorType, document_transformation::ModifiedPrefixPolicy policy);

}  // namespace mongo::pipeline::type_system::transformation
