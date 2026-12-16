// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/pipeline/expression.h"
#include "mongo/db/query/compiler/dependency_analysis/path_view.h"
#include "mongo/db/query/compiler/type_system/path_filter.h"
#include "mongo/db/query/compiler/type_system/type.h"

namespace mongo::pipeline::type_system {

/**
 * Returns the output type of the expression when evaluated on a document of type 'inputType'.
 * A FieldPathExpression returns the type of the path, when evaluated on the document 'inputType'.
 * A CompareExpression of type $eq always evaluates to a boolean, regardless of the input.
 * A ExpressionConstant always evaluates to the type of its constant value.
 * When 'populateObjectFields' is true, the fields of an object type are populated.
 *
 * Examples:
 * - getOutputType({a: int, ...}, '$a') -> int
 * - getOutputType({a: int, ...}, '$a.b') -> missing
 * - getOutputType(object, {$const: 5}) -> int(S)
 * - getOutputType(object, {$const: null}) -> null
 * - getOutputType(object, {$and: []}) -> bool(S)
 * - getOutputType(object, {$const: {a: 1}}) -> {a: int(S)}
 * - getOutputType(object, {$const: {a: 1}}, false) -> object(S)
 */
Type getOutputType(const Type& inputType, const Expression* expr, bool populateObjectFields = true);

/**
 * Returns the type of the document 'inputType' describes, refined by the knowledge that 'expr'
 * evaluated to 'assumeTrue'. An expression carrying no type information returns 'inputType'
 * unchanged.
 * Comparisons which cannot refine the type of the path specified in 'filter' are skipped.
 * 'inputType' must be an object type, since it describes the document root. The returned type
 * is an object type too, or 'never' when the predicate cannot be satisfied by any document.
 * An expression like {$eq: ['$a', 1]} which is known to evaluate to 'assumeTrue' can narrow the
 * type of the field 'a' in the document 'inputType'.
 *
 * Examples:
 * - narrowType(object, {$eq: ['$a.b', 1]}, true)
 *      -> {a: {b: number(S), ...}, ...}
 * - narrowType({a: string, ...}, {$eq: ['$a', 1]}, true)
 *      -> never
 * - narrowType(object, {$eq: ['$a.b', 1]}, false)
 *      -> object
 */
Type narrowType(Type inputType,
                const Expression* expr,
                bool assumeTrue,
                const PathFilter& filter = {});

namespace expression {
enum class PathSemantics {
    /// Mirrors the semantics of an ExpressionFieldPath, e.g. "$a.b".
    kFieldPath,
    /// Not modelled. E.g. $getField.
    kOther,
};

/**
 * Returns the type 'path' evaluates to on 'inputType', when traversed following the given path
 * traversal semantics.
 */
Type traversePath(Type inputType, PathView path, PathSemantics semantics);

/**
 * Returns 'inputType' refined by the knowledge that a 'path' evaluated to a value of 'constraint'
 * if 'assumeTrue', and outside of it otherwise. Leaves 'inputType' unchanged if the given semantics
 * are not modelled.
 */
Type narrowPath(
    Type inputType, PathView path, PathSemantics semantics, Type constraint, bool assumeTrue);
}  // namespace expression

}  // namespace mongo::pipeline::type_system
