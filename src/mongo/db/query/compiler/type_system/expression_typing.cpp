// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/type_system/expression_typing.h"

#include "mongo/db/pipeline/expression.h"
#include "mongo/logv2/log.h"
#include "mongo/util/assert_util.h"

#include <array>
#include <utility>

#include <boost/optional/optional.hpp>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQuery

namespace mongo::pipeline::type_system {
namespace {

/**
 * Computes the output type for the given expression.
 * An expression left without an override sets the output type to 'any', which is always valid.
 */
struct GetOutputTypeExpressionVisitor final
    : public SelectiveConstExpressionVisitorBase<GetOutputTypeExpressionVisitor> {
    using SelectiveConstExpressionVisitorBase<GetOutputTypeExpressionVisitor>::visit;

    GetOutputTypeExpressionVisitor(const Type& inputType, bool populateObjectFields)
        : inputType(inputType), populateObjectFields(populateObjectFields) {}

    template <typename T>
    void visitDefault(const T*) {
        markNotModelled();
    }

    void visit(const ExpressionConstant* expr) override {
        outputType = Type::fromValue(expr->getValue(), populateObjectFields);
    }

    void visit(const ExpressionArray*) override {
        outputType = Type::someArray();
    }

    void visit(const ExpressionObject*) override {
        outputType = Type(BSONType::object, Extent::kSubset);
    }

    void visit(const ExpressionFieldPath* expr) override {
        if (expr->isVariableReference()) {
            // TODO(SERVER-140037): The value of a variable other than ROOT/CURRENT is not modelled.
            markNotModelled();
            return;
        }
        if (expr->isROOT()) {
            outputType = inputType;
            return;
        }
        outputType = expression::traversePath(inputType,
                                              expr->getFieldPathWithoutCurrentPrefix(),
                                              expression::PathSemantics::kFieldPath);
    }

    void visit(const ExpressionNot* expr) override {
        returnsBoolean();
    }

    void visit(const ExpressionOr* expr) override {
        returnsBoolean();
    }

    void visit(const ExpressionAnd* expr) override {
        returnsBoolean();
    }

    void visit(const ExpressionAllElementsTrue*) override {
        returnsBoolean();
    }

    void returnsBoolean() {
        outputType = Type(BSONType::boolean, Extent::kSubset);
    }

    void markNotModelled() {
        outputType = Type::any();
        modelled = false;
    }

    const Type& inputType;
    const bool populateObjectFields;
    Type outputType{Type::any()};
    /// Whether the visited expression is modelled.
    bool modelled = true;
};

const ExpressionFieldPath* getIfExpressionFieldPath(const Expression* expr) {
    const ExpressionFieldPath* path = nullptr;
    FieldPathVisitor visitor([&](const ExpressionFieldPath* fieldPath) { path = fieldPath; });
    expr->acceptVisitor(&visitor);
    return path;
}

/**
 * Returns 'inputType' narrowed by all children assuming each evaluates to 'assumeTrue'.
 * With no children, returns 'inputType' unchanged.
 */
Type narrowByEveryChild(Type inputType,
                        const Expression::ExpressionVector& children,
                        bool assumeTrue,
                        const PathFilter& filter) {
    for (const auto& child : children) {
        inputType = narrowType(std::move(inputType), child.get(), assumeTrue, filter);
    }
    return inputType;
}

/**
 * Returns the union of input types narrowed by each child assuming it evaluates to 'assumeTrue'.
 * This represents inputs for which at least one child has that outcome; with no children, the
 * result is 'never'.
 */
Type narrowBySomeChild(Type inputType,
                       const Expression::ExpressionVector& children,
                       bool assumeTrue,
                       const PathFilter& filter) {
    if (children.size() == 1) {
        return narrowType(std::move(inputType), children.front().get(), assumeTrue, filter);
    }
    Type result = Type::never();
    for (const auto& child : children) {
        result = unionOf(std::move(result), narrowType(inputType, child.get(), assumeTrue, filter));
    }
    return result;
}

struct ComparisonOperands {
    /// The field path whose type should be narrowed.
    const ExpressionFieldPath* path;
    /// The inferred type of the other comparison operand.
    Type otherType;
    /// Whether 'path' is the first (left-hand) comparison operand; determines the direction of
    /// the ordered type constraint.
    bool pathIsFirst;
};

/**
 * Finds a field-path operand at 'pathIndex' and infers the type of the other operand using
 * 'inputType'.
 */
boost::optional<ComparisonOperands> findComparisonOperands(
    const Expression::ExpressionVector& children, const Type& inputType, size_t pathIndex) {
    const ExpressionFieldPath* path = getIfExpressionFieldPath(children[pathIndex].get());
    if (!path || path->isVariableReference() || path->isROOT()) {
        return boost::none;
    }

    Type otherType =
        getOutputType(inputType, children[1 - pathIndex].get(), /* populateObjectFields */ false);
    if (otherType == Type::any()) {
        return boost::none;
    }
    return ComparisonOperands{path, std::move(otherType), pathIndex == 0};
}

/**
 * Returns the type constraint for a comparison expression based on the operands and the comparison
 * operator. 'assumeTrue' indicates whether the comparison is assumed to be true or false. Returns a
 * type representing the constraint on the field-path operand based on the comparison.
 */
Type getComparisonConstraint(const ComparisonOperands& operands,
                             ExpressionCompare::CmpOp op,
                             bool assumeTrue) {
    if (op == ExpressionCompare::EQ || op == ExpressionCompare::NE) {
        const bool assumeEqual = op == ExpressionCompare::EQ ? assumeTrue : !assumeTrue;
        Type constraint = equalityConstraintType(operands.otherType);
        return assumeEqual ? std::move(constraint) : complementOf(std::move(constraint));
    }

    const bool isLess = op == ExpressionCompare::LT || op == ExpressionCompare::LTE;
    tassert(13918801,
            "Expected an ordered comparison",
            isLess || op == ExpressionCompare::GT || op == ExpressionCompare::GTE);
    // For a false comparison, reverse the operator (e.g. !(a < b) becomes a >= b).
    // Complementing the inferred constraint instead can exclude valid values when the bound is a
    // union: for b of type number|string, the constraint for a < b includes all numbers, but
    // a >= b can also hold for numbers (e.g. a = 5, b = 1).
    const bool less = (isLess == operands.pathIsFirst) == assumeTrue;
    const bool inclusive =
        (op == ExpressionCompare::LTE || op == ExpressionCompare::GTE) == assumeTrue;
    return orderingConstraintType(operands.otherType, less, inclusive);
}

/**
 * Narrows the input type by every expression which carries type information.
 * An expression left without an override leaves the input type unchanged, which is always valid.
 */
struct NarrowTypeExpressionVisitor final
    : public SelectiveConstExpressionVisitorBase<NarrowTypeExpressionVisitor> {
    using SelectiveConstExpressionVisitorBase<NarrowTypeExpressionVisitor>::visit;

    NarrowTypeExpressionVisitor(Type inputType, bool assumeTrue, const PathFilter& filter)
        : type(std::move(inputType)), assumeTrue(assumeTrue), filter(filter) {}

    template <typename T>
    void visitDefault(const T*) {
        markNotModelled();
    }

    void visit(const ExpressionConstant* expr) override {
        if (expr->getValue().coerceToBool() != assumeTrue) {
            type = Type::never();
        }
    }

    void visit(const ExpressionNot* expr) override {
        tassert(13918800, "$not must have one operand", expr->getChildren().size() == 1);
        type = narrowType(std::move(type), expr->getChildren().front().get(), !assumeTrue, filter);
    }

    void visit(const ExpressionAnd* expr) override {
        type = assumeTrue ? narrowByEveryChild(std::move(type), expr->getChildren(), true, filter)
                          : narrowBySomeChild(std::move(type), expr->getChildren(), false, filter);
    }

    void visit(const ExpressionOr* expr) override {
        type = assumeTrue ? narrowBySomeChild(std::move(type), expr->getChildren(), true, filter)
                          : narrowByEveryChild(std::move(type), expr->getChildren(), false, filter);
    }

    void visit(const ExpressionAllElementsTrue* expr) override {
        const auto* array = dynamic_cast<const ExpressionArray*>(expr->getChildren().front().get());
        if (!array) {
            markNotModelled();
            return;
        }

        type = assumeTrue ? narrowByEveryChild(std::move(type), array->getChildren(), true, filter)
                          : narrowBySomeChild(std::move(type), array->getChildren(), false, filter);
    }

    void visit(const ExpressionCompare* expr) override {
        const auto op = expr->getOp();

        const auto& children = expr->getChildren();
        tassert(13598400, "ExpressionCompare must have two operands", children.size() == 2);

        const bool isEquality = op == ExpressionCompare::EQ || op == ExpressionCompare::NE;
        const bool isInequality = op == ExpressionCompare::LT || op == ExpressionCompare::LTE ||
            op == ExpressionCompare::GT || op == ExpressionCompare::GTE;
        if (!isEquality && !isInequality) {
            markNotModelled();
            return;
        }

        // Under negated equality, only a singleton type identifies the other operand's value.
        const bool requireSingleton =
            isEquality && (op == ExpressionCompare::EQ ? !assumeTrue : assumeTrue);
        // Infer both constraints from the same input so neither depends on operand order.
        std::array operandsByPath{findComparisonOperands(children, type, 0),
                                  findComparisonOperands(children, type, 1)};
        for (auto& operands : operandsByPath) {
            if (!operands || (requireSingleton && !operands->otherType.isSingletonType())) {
                continue;
            }
            Type constraint = getComparisonConstraint(*operands, op, assumeTrue);
            const FieldPath path = operands->path->getFieldPathWithoutCurrentPrefix();
            if (!filter.canRefine(path, constraint)) {
                continue;
            }
            type = expression::narrowPath(std::move(type),
                                          path,
                                          expression::PathSemantics::kFieldPath,
                                          std::move(constraint),
                                          true);
            if (type.isNever()) {
                return;
            }
        }
    }

    void markNotModelled() {
        modelled = false;
    }

    /// The input type, narrowed by every expression which carries type information so far.
    Type type;
    bool assumeTrue;
    const PathFilter& filter;
    /// Whether the visited expression is modelled.
    bool modelled = true;
};

}  // namespace

Type getOutputType(const Type& inputType, const Expression* expr, bool populateObjectFields) {
    // A document which cannot exist cannot be evaluated on.
    if (inputType.isNever()) {
        return Type::never();
    }
    tassert(13598201, "Input type must be an object type", inputType.hasOnlyType(BSONType::object));

    GetOutputTypeExpressionVisitor visitor(inputType, populateObjectFields);
    expr->acceptVisitor(&visitor);
    if (!visitor.modelled) {
        LOGV2_DEBUG(13985901,
                    5,
                    "Output type of expression is not inferred",
                    "expression"_attr = redact(expr->serialize().toString()));
    }

    return std::move(visitor.outputType);
}

Type narrowType(Type inputType, const Expression* expr, bool assumeTrue, const PathFilter& filter) {
    // A document which cannot exist cannot be narrowed any further.
    if (inputType.isNever()) {
        return inputType;
    }
    tassert(13598202, "Input type must be an object type", inputType.hasOnlyType(BSONType::object));

    NarrowTypeExpressionVisitor visitor(std::move(inputType), assumeTrue, filter);
    expr->acceptVisitor(&visitor);
    if (!visitor.modelled) {
        LOGV2_DEBUG(13985902,
                    5,
                    "Narrowing by expression is not supported",
                    "expression"_attr = redact(expr->serialize().toString()));
    }

    tassert(13598203,
            "Narrowed type must be an object type or never",
            visitor.type.hasOnlyType(BSONType::object) || visitor.type.isNever());
    return std::move(visitor.type);
}

namespace expression {
namespace {
Type traverseFieldPath(Type inputType, PathView path);

/// Returns the type of the given path in given object type.
Type traverseObject(Type inputType, PathView path) {
    Type field = inputType.getField(path.front());
    auto tail = path.tail();
    if (!tail) {
        return field;
    }
    return traverseFieldPath(std::move(field), *tail);
}

/// Returns the type 'path' evaluates to on inputType when traversed following FieldPath semantics.
Type traverseFieldPath(Type inputType, PathView path) {
    Type result = Type::never();
    if (inputType.hasType(BSONType::object)) {
        result = traverseObject(inputType, path);
    }
    if (inputType.hasType(BSONType::array)) {
        // If there is an array along the path, we treat everything beneath it as possibly an array.
        result = unionOf(std::move(result), Type::someArray());
    }
    if (!intersectionOf(std::move(inputType), Type::anyScalar()).isNever()) {
        // If there may be a scalar along the path, the result might be missing.
        result = unionOf(std::move(result), Type::missing());
    }
    return result;
}

/// Returns a type describing documents where traversing 'path' following ExpressionFieldPath
/// semantics can produce 'leaf'.
Type documentTypeFromLeaf(PathView path, Type leaf) {
    // Traversing a path inside an array causes the result to be wrapped in an array. Hence an array
    // along the path prefix is only possible if the leaf can be one.
    Type prefixTypes = intersectionOf(leaf, Type::anyArray());
    // Traversing a scalar value produces missing. Hence a scalar type along the path prefix is
    // only possible if the leaf can be missing.
    if (leaf.hasType(BSONType::eoo)) {
        prefixTypes = unionOf(std::move(prefixTypes), Type::anyScalar());
    }

    // Build the full nested Type based on what we know about the leaf. E.g. for the path "a.b.c",
    // the full type would be {a: prefixTypes | {b: prefixTypes | {c: leaf}}}.
    Type result = std::move(leaf);
    for (boost::optional<PathView> prefix = path; prefix; prefix = prefix->removeLast()) {
        Type object = Type::anyObject();
        object.setField(prefix->back(), std::move(result));
        result = unionOf(prefixTypes, std::move(object));
    }
    return result;
}
}  // namespace

Type traversePath(Type inputType, PathView path, PathSemantics semantics) {
    switch (semantics) {
        case PathSemantics::kFieldPath:
            return traverseFieldPath(std::move(inputType), path);
        case PathSemantics::kOther:
            // Not modelled.
            return Type::any();
    }
    MONGO_UNREACHABLE_TASSERT(13597800);
}

Type narrowPath(
    Type inputType, PathView path, PathSemantics semantics, Type constraint, bool assumeTrue) {
    // A document which cannot exist cannot be narrowed any further.
    if (inputType.isNever()) {
        return inputType;
    }

    switch (semantics) {
        case PathSemantics::kFieldPath: {
            Type leaf = assumeTrue ? std::move(constraint) : complementOf(std::move(constraint));
            Type docType = documentTypeFromLeaf(path, std::move(leaf));
            return intersectionOf(std::move(inputType), std::move(docType));
        }
        case PathSemantics::kOther:
            // Not modelled.
            return inputType;
    }
    MONGO_UNREACHABLE_TASSERT(13598100);
}
}  // namespace expression

}  // namespace mongo::pipeline::type_system
