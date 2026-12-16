// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0


#include "mongo/base/data_type_endian.h"
#include "mongo/base/data_view.h"
#include "mongo/bson/bsontypes.h"
#include "mongo/db/exec/convert_utils.h"
#include "mongo/db/exec/document_value/value_comparator.h"
#include "mongo/db/exec/expression/evaluate.h"
#include "mongo/db/memory_tracking/memory_usage_tracker.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <numeric>
#include <string_view>

#include <boost/optional.hpp>

namespace mongo {

namespace exec::expression {

ValueFlatUnorderedSet arrayToUnorderedSet(const Value& val,
                                          const ValueComparator& valueComparator) {
    const std::vector<Value>& array = val.getArray();
    ValueFlatUnorderedSet valueSet = valueComparator.makeFlatUnorderedValueSet();
    valueSet.insert(array.begin(), array.end());
    return valueSet;
}

namespace {
/**
 * Represents a reference into an array of Values by index.
 *
 * Provides convenience methods to inspect either the index, or the
 * referred-to Value.
 *
 */
class IndexedValueRef {
public:
    using Index = int;
    IndexedValueRef(int index) : _index(index) {}

    Index index() const {
        return _index;
    }

    const Value& resolve(const std::vector<Value>& values) const {
        return values[_index];
    }

    int _index;
};

/**
 * Compare IndexedValueRef instances by *index*.
 */
class LessThanByIndex {
public:
    using Index = IndexedValueRef::Index;

    bool operator()(const auto& a, const auto& b) const {
        return _index(a) < _index(b);
    }

private:
    static Index _index(const IndexedValueRef& ref) {
        return ref.index();
    }
    static Index _index(const Index& value) {
        return value;
    }
};


/**
 * Compare IndexedValueRef instances by *referred-to value*.
 *
 * Requires references to both the underlying array, and a ValueComparator
 * to give correct collation semantics.
 */
class LessThanByValue {
public:
    LessThanByValue(const std::vector<Value>& array, const ValueComparator& comp)
        : _array(array), _lessThan(comp.getLessThan()) {}
    bool operator()(const auto& a, const auto& b) const {
        return _lessThan(_resolve(a), _resolve(b));
    }

private:
    const Value& _resolve(const IndexedValueRef& ref) const {
        return ref.resolve(_array);
    }
    static const Value& _resolve(const Value& value) {
        return value;
    }
    const std::vector<Value>& _array;
    ValueComparator::LessThan _lessThan;
};

/**
 * Implementation of a helper for looking up search values in a constant array.
 *
 * Used in $indexOfArray.
 */
class ArrayLookupHelperImpl final : public ArrayLookupHelper {
public:
    ArrayLookupHelperImpl(const std::vector<Value>& array, const ValueComparator& comp)
        : _lessThanByValue(array, comp), _indexes(array.size(), 0) {
        // Initialise a vector of indexes, 0 - N.
        std::iota(_indexes.begin(), _indexes.end(), 0);
        // Sort the indexes in the array by (Value, Index), lexicographically.
        // The array starts sorted by Index, so stable_sort could be used here (a little cheaper to
        // compare) but it may internally allocate buffers, and our goal is minimal memory usage.
        LessThanByIndex lessThanByIndex{};
        std::sort(_indexes.begin(), _indexes.end(), [&](const auto& refA, const auto& refB) {
            auto cmpValue = comp.compare(refA.resolve(array), refB.resolve(array));
            if (cmpValue) {
                return cmpValue < 0;
            }
            return lessThanByIndex(refA, refB);
        });
    }

    /**
     * Search for the first occurrence of `searchKey` in the underlying array appearing in the
     * subspan [startIndex, endIndex)
     */
    [[nodiscard]] Index lookup(const Value& searchKey, int startIndex, int endIndex) override {
        // _indexes is sorted by (Value, Index).
        // Search for the range of entries for which the *value* equals `searchKey`.
        auto [begin, end] =
            std::equal_range(_indexes.begin(), _indexes.end(), searchKey, _lessThanByValue);

        // Now we have a range of entries with _equivalent_ values, and with _increasing_ indexes.
        // Skip forward to the first entry with index >= `startIndex` by binary search rather than
        // linearly searching them all.
        begin = std::lower_bound(begin, end, startIndex, LessThanByIndex{});

        // Begin now points to the _first_ entry with matching value (determined by equal_range)
        // *and* index >= startIndex (from the lower_bound), or == end. The entry now only needs to
        // be checked against the endIndex.
        if (begin != end && begin->index() < endIndex) {
            return begin->index();
        }

        // No entries matched by value AND fell in the range [startIndex, endIndex)
        return -1;
    }
    LessThanByValue _lessThanByValue;
    std::vector<IndexedValueRef> _indexes;
};
}  // namespace

std::unique_ptr<ArrayLookupHelper> makeLookupHelper(const std::vector<Value>& array,
                                                    const ValueComparator& comp,
                                                    SimpleMemoryUsageTracker& tracker,
                                                    OperationContext* opCtx) {
    // The lookup helper costs additional memory usage, but if it would exceed the limits
    // we can fall back to linear search of the array (same as if the array were not const).
    const int64_t helperBytes = static_cast<int64_t>(array.size() * sizeof(IndexedValueRef));
    tracker.add(helperBytes);
    if (!tracker.withinMemoryLimit(opCtx)) {
        tracker.add(-helperBytes);
        // No helper constructed, query will linear search the array.
        return nullptr;
    }
    return std::make_unique<ArrayLookupHelperImpl>(array, comp);
}

ValueUnorderedMap<std::vector<int>> arrayToIndexMap(const Value& val,
                                                    const ValueComparator& valueComparator) {
    const std::vector<Value>& array = val.getArray();
    // To handle the case of duplicate values the values need to map to a vector of indecies.
    ValueUnorderedMap<std::vector<int>> indexMap =
        valueComparator.makeUnorderedValueMap<std::vector<int>>();

    for (int i = 0; i < int(array.size()); i++) {
        indexMap[array[i]].push_back(i);
    }
    return indexMap;
}

Value evaluate(const ExpressionArray& expr,
               const Document& root,
               Variables* variables,
               const EvaluationContext& ctx) {
    auto& children = expr.getChildren();
    std::vector<Value> values;
    values.reserve(children.size());

    BatchedExpressionMemoryCharger memCharger(expr, ctx);

    for (auto&& child : children) {
        Value elemVal = child->evaluate(root, variables, ctx);
        Value& stored =
            values.emplace_back(elemVal.missing() ? Value(BSONNULL) : std::move(elemVal));

        memCharger.add(static_cast<int64_t>(stored.getApproximateSize()));
    }
    memCharger.flush();
    return Value(std::move(values));
}

namespace {
Value arrayElemAt(const ExpressionNary& self, Value array, Value indexArg) {
    if (array.nullish() || indexArg.nullish()) {
        return Value(BSONNULL);
    }

    size_t arity = self.getOperandList().size();
    uassert(28689,
            str::stream() << self.getOpName() << "'s "
                          << (arity == 1 ? "argument" : "first argument")
                          << " must be an array, but is " << typeName(array.getType()),
            array.isArray());
    uassert(28690,
            str::stream() << self.getOpName() << "'s second argument must be a numeric value,"
                          << " but is " << typeName(indexArg.getType()),
            indexArg.numeric());
    uassert(28691,
            str::stream() << self.getOpName() << "'s second argument must be representable as"
                          << " a 32-bit integer: " << indexArg.coerceToDouble(),
            indexArg.integral());

    long long i = indexArg.coerceToLong();
    if (i < 0 && static_cast<size_t>(std::abs(i)) > array.getArrayLength()) {
        // Positive indices that are too large are handled automatically by Value.
        return Value();
    } else if (i < 0) {
        // Index from the back of the array.
        i = array.getArrayLength() + i;
    }
    const size_t index = static_cast<size_t>(i);
    return array[index];
}
}  // namespace

Value evaluate(const ExpressionArrayElemAt& expr,
               const Document& root,
               Variables* variables,
               const EvaluationContext& ctx) {
    auto& children = expr.getChildren();
    const Value array = children[0]->evaluate(root, variables, ctx);
    const Value indexArg = children[1]->evaluate(root, variables, ctx);
    return arrayElemAt(expr, array, indexArg);
}

Value evaluate(const ExpressionFirst& expr,
               const Document& root,
               Variables* variables,
               const EvaluationContext& ctx) {
    auto& children = expr.getChildren();
    const Value array = children[0]->evaluate(root, variables, ctx);
    return arrayElemAt(expr, array, Value(0));
}

Value evaluate(const ExpressionLast& expr,
               const Document& root,
               Variables* variables,
               const EvaluationContext& ctx) {
    auto& children = expr.getChildren();
    const Value array = children[0]->evaluate(root, variables, ctx);
    return arrayElemAt(expr, array, Value(-1));
}

Value evaluate(const ExpressionObjectToArray& expr,
               const Document& root,
               Variables* variables,
               const EvaluationContext& ctx) {
    auto& children = expr.getChildren();
    const Value targetVal = children[0]->evaluate(root, variables, ctx);

    if (targetVal.nullish()) {
        return Value(BSONNULL);
    }

    uassert(40390,
            str::stream() << "$objectToArray requires a document input, found: "
                          << typeName(targetVal.getType()),
            (targetVal.getType() == BSONType::object));

    std::vector<Value> output;

    FieldIterator iter = targetVal.getDocument().fieldIterator();
    while (iter.more()) {
        Document::FieldPair pair = iter.next();
        MutableDocument keyvalue;
        keyvalue.addField("k", Value(pair.first));
        keyvalue.addField("v", std::move(pair.second));
        output.push_back(keyvalue.freezeToValue());
    }

    return Value(std::move(output));
}

Value evaluate(const ExpressionArrayToObject& expr,
               const Document& root,
               Variables* variables,
               const EvaluationContext& ctx) {
    auto& children = expr.getChildren();
    const Value input = children[0]->evaluate(root, variables, ctx);
    if (input.nullish()) {
        return Value(BSONNULL);
    }

    uassert(40386,
            str::stream() << "$arrayToObject requires an array input, found: "
                          << typeName(input.getType()),
            input.isArray());

    MutableDocument output;
    const std::vector<Value>& array = input.getArray();
    if (array.empty()) {
        return output.freezeToValue();
    }

    // There are two accepted input formats in an array: [ [key, val] ] or [ {k:key, v:val} ]. The
    // first array element determines the format for the rest of the array. Mixing input formats is
    // not allowed.
    bool inputArrayFormat;
    if (array[0].isArray()) {
        inputArrayFormat = true;
    } else if (array[0].getType() == BSONType::object) {
        inputArrayFormat = false;
    } else {
        uasserted(40398,
                  str::stream() << "Unrecognised input type format for $arrayToObject: "
                                << typeName(array[0].getType()));
    }

    for (auto&& elem : array) {
        if (inputArrayFormat == true) {
            uassert(
                40396,
                str::stream() << "$arrayToObject requires a consistent input format. Elements must"
                                 "all be arrays or all be objects. Array was detected, now found: "
                              << typeName(elem.getType()),
                elem.isArray());

            const std::vector<Value>& valArray = elem.getArray();

            uassert(40397,
                    str::stream() << "$arrayToObject requires an array of size 2 arrays,"
                                     "found array of size: "
                                  << valArray.size(),
                    (valArray.size() == 2));

            uassert(40395,
                    str::stream() << "$arrayToObject requires an array of key-value pairs, where "
                                     "the key must be of type string. Found key type: "
                                  << typeName(valArray[0].getType()),
                    (valArray[0].getType() == BSONType::string));

            auto keyName = valArray[0].getStringData();

            uassert(4940400,
                    "Key field cannot contain an embedded null byte",
                    keyName.find('\0') == std::string::npos);

            output[keyName] = valArray[1];

        } else {
            uassert(
                40391,
                str::stream() << "$arrayToObject requires a consistent input format. Elements must"
                                 "all be arrays or all be objects. Object was detected, now found: "
                              << typeName(elem.getType()),
                (elem.getType() == BSONType::object));

            uassert(40392,
                    str::stream() << "$arrayToObject requires an object keys of 'k' and 'v'. "
                                     "Found incorrect number of keys:"
                                  << elem.getDocument().computeSize(),
                    (elem.getDocument().computeSize() == 2));

            Value key = elem.getDocument().getField("k");
            Value value = elem.getDocument().getField("v");

            uassert(40393,
                    str::stream() << "$arrayToObject requires an object with keys 'k' and 'v'. "
                                     "Missing either or both keys from: "
                                  << elem.toString(),
                    (!key.missing() && !value.missing()));

            uassert(
                40394,
                str::stream() << "$arrayToObject requires an object with keys 'k' and 'v', where "
                                 "the value of 'k' must be of type string. Found type: "
                              << typeName(key.getType()),
                (key.getType() == BSONType::string));

            auto keyName = key.getStringData();

            uassert(4940401,
                    "Key field cannot contain an embedded null byte",
                    keyName.find('\0') == std::string::npos);

            output[keyName] = value;
        }
    }

    return output.freezeToValue();
}

Value evaluate(const ExpressionConcatArrays& expr,
               const Document& root,
               Variables* variables,
               const EvaluationContext& ctx) {
    auto& children = expr.getChildren();
    const size_t n = children.size();
    std::vector<Value> values;

    BatchedExpressionMemoryCharger memCharger(expr, ctx);

    for (size_t i = 0; i < n; ++i) {
        Value val = children[i]->evaluate(root, variables, ctx);
        if (val.nullish()) {
            return Value(BSONNULL);
        }

        uassert(28664,
                str::stream() << expr.getOpName() << " only supports arrays, not "
                              << typeName(val.getType()),
                val.isArray());

        const auto& subValues = val.getArray();
        size_t valuesSize = 0;
        for (const auto& v : subValues) {
            valuesSize += v.getApproximateSize();
        }
        values.insert(values.end(), subValues.begin(), subValues.end());
        memCharger.add(static_cast<int64_t>(valuesSize));
    }
    memCharger.flush();
    return Value(std::move(values));
}

namespace {

struct Arguments {
    Arguments(Value targetOfSearch, int startIndex, int endIndex)
        : targetOfSearch(targetOfSearch), startIndex(startIndex), endIndex(endIndex) {}

    Value targetOfSearch;
    int startIndex;
    int endIndex;
};

void uassertIfNotIntegralAndNonNegative(Value val,
                                        std::string_view expressionName,
                                        std::string_view argumentName) {
    uassert(9711600,
            str::stream() << expressionName << "requires an integral " << argumentName
                          << ", found a value of type: " << typeName(val.getType())
                          << ", with value: " << val.toString(),
            val.integral());
    uassert(9711601,
            str::stream() << expressionName << " requires a nonnegative " << argumentName
                          << ", found: " << val.toString(),
            val.coerceToInt() >= 0);
}

/**
 * When given 'operands' which correspond to the arguments to $indexOfArray, evaluates and
 * validates the target value, starting index, and ending index arguments and returns their
 * values as a Arguments struct. The starting index and ending index are optional, so as default
 * 'startIndex' will be 0 and 'endIndex' will be the length of the input array. Throws a
 * UserException if the values are found to be invalid in some way, e.g. if the indexes are not
 * numbers.
 */
Arguments evaluateAndValidateArguments(const ExpressionIndexOfArray& expr,
                                       const Document& root,
                                       const Expression::ExpressionVector& operands,
                                       size_t arrayLength,
                                       Variables* variables,
                                       const EvaluationContext& ctx) {

    int startIndex = 0;
    if (operands.size() > 2) {
        Value startIndexArg = operands[2]->evaluate(root, variables, ctx);
        uassertIfNotIntegralAndNonNegative(startIndexArg, expr.getOpName(), "starting index");

        startIndex = startIndexArg.coerceToInt();
    }

    int endIndex = arrayLength;
    if (operands.size() > 3) {
        Value endIndexArg = operands[3]->evaluate(root, variables, ctx);
        uassertIfNotIntegralAndNonNegative(endIndexArg, expr.getOpName(), "ending index");
        // Don't let 'endIndex' exceed the length of the array.

        endIndex = std::min(static_cast<int>(arrayLength), endIndexArg.coerceToInt());
    }
    return {operands[1]->evaluate(root, variables, ctx), startIndex, endIndex};
}
}  // namespace

Value evaluate(const ExpressionIndexOfArray& expr,
               const Document& root,
               Variables* variables,
               const EvaluationContext& ctx) {
    auto& children = expr.getChildren();
    Value arrayArg = children[0]->evaluate(root, variables, ctx);

    if (arrayArg.nullish()) {
        return Value(BSONNULL);
    }

    uassert(40090,
            str::stream() << "$indexOfArray requires an array as a first argument, found: "
                          << typeName(arrayArg.getType()),
            arrayArg.isArray());

    const std::vector<Value>& array = arrayArg.getArray();
    auto args = evaluateAndValidateArguments(expr, root, children, array.size(), variables, ctx);

    if (auto helper = expr.getLookupHelper()) {
        return Value(helper->lookup(args.targetOfSearch, args.startIndex, args.endIndex));
    } else {
        for (int i = args.startIndex; i < args.endIndex; i++) {
            if (expr.getExpressionContext()->getValueComparator().evaluate(array[i] ==
                                                                           args.targetOfSearch)) {
                return Value(static_cast<int>(i));
            }
        }
    }

    // The value was not found in the specified range.
    return Value(-1);
}

Value evaluate(const ExpressionIsArray& expr,
               const Document& root,
               Variables* variables,
               const EvaluationContext& ctx) {
    auto& children = expr.getChildren();
    Value argument = children[0]->evaluate(root, variables, ctx);
    return Value(argument.isArray());
}

Value evaluate(const ExpressionReverseArray& expr,
               const Document& root,
               Variables* variables,
               const EvaluationContext& ctx) {
    auto& children = expr.getChildren();
    Value input(children[0]->evaluate(root, variables, ctx));

    if (input.nullish()) {
        return Value(BSONNULL);
    }

    uassert(34435,
            str::stream() << "The argument to $reverseArray must be an array, but was of type: "
                          << typeName(input.getType()),
            input.isArray());

    if (input.getArrayLength() < 2) {
        return input;
    }

    std::vector<Value> array = input.getArray();
    std::reverse(array.begin(), array.end());
    return Value(std::move(array));
}

Value evaluate(const ExpressionSortArray& expr,
               const Document& root,
               Variables* variables,
               const EvaluationContext& ctx) {
    Value input(expr.getInput()->evaluate(root, variables, ctx));

    if (input.nullish()) {
        return Value(BSONNULL);
    }

    uassert(2942504,
            str::stream() << "The input argument to $sortArray must be an array, but was of type: "
                          << typeName(input.getType()),
            input.isArray());

    if (input.getArrayLength() < 2) {
        return input;
    }

    std::vector<Value> array = input.getArray();
    const PatternValueCmp& cmp = expr.getSortBy();

    if (cmp.useWholeValue) {
        std::sort(array.begin(), array.end(), cmp);
        return Value(std::move(array));
    }

    // Pre-extract sort keys once per element rather than re-extracting inside the comparator on
    // every comparison. Each extraction requires a Value->BSONObj conversion and dotted-path
    // traversal, which dominates sort cost for pattern-based sorts on arrays of objects.
    BatchedExpressionMemoryCharger memCharger(expr, ctx, ExpressionSortArray::kName);
    // Note that we use an ordinary int for the array indexes rather than a size_t here.
    // We get a solid 5% bump in performance with a 32-bit int, which seems worth it
    // given that arrays larger than INT_MAX are too large to fit in a BSON document.
    static_assert(BSONObjMaxUserSize <= std::numeric_limits<int>::max());
    std::vector<std::pair<BSONObj, int>> keysAndIdx;
    keysAndIdx.reserve(array.size());
    for (int i = 0; i < std::ssize(array); ++i) {
        auto key = cmp.extractSortKey(array[i]);
        int64_t keySize = static_cast<int64_t>(key.objsize() + sizeof(int));
        keysAndIdx.emplace_back(std::move(key), i);
        memCharger.add(keySize);
    }
    memCharger.flush();

    std::sort(keysAndIdx.begin(), keysAndIdx.end(), [&](const auto& a, const auto& b) {
        return a.first.woCompare(b.first, cmp.sortPattern, false, cmp.collator) < 0;
    });

    std::vector<Value> sorted;
    sorted.reserve(array.size());
    for (const auto& [_, i] : keysAndIdx) {
        sorted.push_back(std::move(array[i]));
    }
    return Value(std::move(sorted));
}

Value evaluate(const ExpressionTopN& expr,
               const Document& root,
               Variables* variables,
               const EvaluationContext& ctx) {
    Value nVal(expr.getN()->evaluate(root, variables, ctx));
    Value input(expr.getInput()->evaluate(root, variables, ctx));

    if (nVal.nullish() || input.nullish()) {
        return Value(BSONNULL);
    }

    uassert(721210,
            str::stream() << "The 'n' argument to $topN must be an integer, but was of type: "
                          << typeName(nVal.getType()),
            nVal.integral64Bit());

    uassert(721211,
            str::stream() << "The input argument to $topN must be an array, but was of type: "
                          << typeName(input.getType()),
            input.isArray());

    int64_t n = nVal.coerceToLong();
    uassert(721212, "$topN requires 'n' to be non-negative", n >= 0);

    std::vector<Value> array = input.getArray();

    // Sort the first n elements
    // Partial Sort uses a heap and sorts in N*log(n) time
    std::partial_sort(array.begin(),
                      array.begin() + std::min(static_cast<size_t>(n), array.size()),
                      array.end(),
                      expr.getSortBy());

    // If n is greater than or equal to array size, return the entire sorted array
    if (static_cast<size_t>(n) >= array.size()) {
        return Value(std::move(array));
    }

    // Take top n elements
    array.resize(n);
    return Value(std::move(array));
}

Value evaluate(const ExpressionTop& expr,
               const Document& root,
               Variables* variables,
               const EvaluationContext& ctx) {
    Value input(expr.getInput()->evaluate(root, variables, ctx));

    if (input.nullish()) {
        return Value(BSONNULL);
    }

    uassert(721213,
            str::stream() << "The input argument to $top must be an array, but was of type: "
                          << typeName(input.getType()),
            input.isArray());

    const auto& array = input.getArray();

    if (array.empty()) {
        return Value(BSONNULL);
    }

    // Find the first element under the sort comparator (consistent with $topN)
    auto minIt = std::min_element(array.begin(), array.end(), expr.getSortBy());
    return *minIt;
}

Value evaluate(const ExpressionBottomN& expr,
               const Document& root,
               Variables* variables,
               const EvaluationContext& ctx) {
    Value nVal(expr.getN()->evaluate(root, variables, ctx));
    Value input(expr.getInput()->evaluate(root, variables, ctx));

    if (nVal.nullish() || input.nullish()) {
        return Value(BSONNULL);
    }

    uassert(721214,
            str::stream() << "The 'n' argument to $bottomN must be an integer, but was of type: "
                          << typeName(nVal.getType()),
            nVal.integral64Bit());

    uassert(721215,
            str::stream() << "The input argument to $bottomN must be an array, but was of type: "
                          << typeName(input.getType()),
            input.isArray());

    int64_t n = nVal.coerceToLong();
    uassert(721216, "$bottomN requires 'n' to be non-negative", n >= 0);

    std::vector<Value> array = input.getArray();

    auto inverse = [](const PatternValueCmp& cmp) {
        return [cmp](const Value& lhs, const Value& rhs) {
            return cmp(rhs, lhs);
        };
    };

    std::partial_sort(array.rbegin(),
                      array.rbegin() + std::min(static_cast<size_t>(n), array.size()),
                      array.rend(),
                      inverse(expr.getSortBy()));

    // If n is greater than or equal to array size, return the entire sorted array
    if (static_cast<size_t>(n) >= array.size()) {
        return Value(std::move(array));
    }

    // Take bottom n elements
    array.erase(array.begin(), array.end() - n);

    return Value(std::move(array));
}

Value evaluate(const ExpressionBottom& expr,
               const Document& root,
               Variables* variables,
               const EvaluationContext& ctx) {
    Value input(expr.getInput()->evaluate(root, variables, ctx));

    if (input.nullish()) {
        return Value(BSONNULL);
    }

    uassert(721217,
            str::stream() << "The input argument to $bottom must be an array, but was of type: "
                          << typeName(input.getType()),
            input.isArray());

    const auto& array = input.getArray();

    if (array.empty()) {
        return Value(BSONNULL);
    }

    // Find the last element under the sort comparator (consistent with $bottomN)
    auto maxIt = std::max_element(array.begin(), array.end(), expr.getSortBy());
    return *maxIt;
}

namespace {

ValueSet arrayToSet(const Value& val, const ValueComparator& valueComparator) {
    const std::vector<Value>& array = val.getArray();
    ValueSet valueSet = valueComparator.makeOrderedValueSet();
    valueSet.insert(array.begin(), array.end());
    return valueSet;
}

bool setEqualsHelper(const ValueFlatUnorderedSet& lhs,
                     const ValueFlatUnorderedSet& rhs,
                     const ValueComparator& valueComparator) {
    if (lhs.size() != rhs.size()) {
        return false;
    }
    for (const auto& entry : lhs) {
        if (!rhs.count(entry)) {
            return false;
        }
    }
    return true;
}

}  // namespace

Value evaluate(const ExpressionSetDifference& expr,
               const Document& root,
               Variables* variables,
               const EvaluationContext& ctx) {
    auto& children = expr.getChildren();
    const Value lhs = children[0]->evaluate(root, variables, ctx);
    const Value rhs = children[1]->evaluate(root, variables, ctx);

    if (lhs.nullish() || rhs.nullish()) {
        return Value(BSONNULL);
    }

    uassert(17048,
            str::stream() << "both operands of $setDifference must be arrays. First "
                          << "argument is of type: " << typeName(lhs.getType()),
            lhs.isArray());
    uassert(17049,
            str::stream() << "both operands of $setDifference must be arrays. Second "
                          << "argument is of type: " << typeName(rhs.getType()),
            rhs.isArray());

    ValueSet rhsSet = arrayToSet(rhs, expr.getExpressionContext()->getValueComparator());
    const std::vector<Value>& lhsArray = lhs.getArray();
    std::vector<Value> returnVec;

    for (std::vector<Value>::const_iterator it = lhsArray.begin(); it != lhsArray.end(); ++it) {
        // rhsSet serves the dual role of filtering out elements that were originally present
        // in RHS and of eleminating duplicates from LHS
        if (rhsSet.insert(*it).second) {
            returnVec.push_back(*it);
        }
    }
    return Value(std::move(returnVec));
}

Value evaluate(const ExpressionSetEquals& expr,
               const Document& root,
               Variables* variables,
               const EvaluationContext& ctx) {
    auto& children = expr.getChildren();
    const size_t n = children.size();
    const auto& valueComparator = expr.getExpressionContext()->getValueComparator();

    auto evaluateChild = [&](size_t index) {
        const Value entry = children[index]->evaluate(root, variables, ctx);
        uassert(17044,
                str::stream() << "All operands of $setEquals must be arrays. " << (index + 1)
                              << "-th argument is of type: " << typeName(entry.getType()),
                entry.isArray());
        ValueFlatUnorderedSet entrySet = valueComparator.makeFlatUnorderedValueSet();
        entrySet.insert(entry.getArray().begin(), entry.getArray().end());
        return entrySet;
    };

    const auto& cachedConstant = expr.getCachedConstant();
    size_t lhsIndex = cachedConstant ? cachedConstant->first : 0;
    // The $setEquals expression has at least two children, so accessing the first child without
    // check is fine.
    boost::optional<ValueFlatUnorderedSet> evaluatedLhs;
    const auto& lhs = [&]() -> const ValueFlatUnorderedSet& {
        if (cachedConstant) {
            return cachedConstant->second;
        }
        evaluatedLhs.emplace(evaluateChild(0));
        return *evaluatedLhs;
    }();

    for (size_t i = 0; i < n; i++) {
        if (i != lhsIndex) {
            ValueFlatUnorderedSet rhs = evaluateChild(i);
            if (!setEqualsHelper(lhs, rhs, valueComparator)) {
                return Value(false);
            }
        }
    }
    return Value(true);
}

Value evaluate(const ExpressionSetIntersection& expr,
               const Document& root,
               Variables* variables,
               const EvaluationContext& ctx) {
    auto& children = expr.getChildren();
    const size_t n = children.size();
    const auto& valueComparator = expr.getExpressionContext()->getValueComparator();
    ValueSet currentIntersection = valueComparator.makeOrderedValueSet();
    for (size_t i = 0; i < n; i++) {
        const Value nextEntry = children[i]->evaluate(root, variables, ctx);
        if (nextEntry.nullish()) {
            return Value(BSONNULL);
        }
        uassert(17047,
                str::stream() << "All operands of $setIntersection must be arrays. One "
                              << "argument is of type: " << typeName(nextEntry.getType()),
                nextEntry.isArray());

        if (i == 0) {
            currentIntersection.insert(nextEntry.getArray().begin(), nextEntry.getArray().end());
        } else if (!currentIntersection.empty()) {
            ValueSet nextSet = arrayToSet(nextEntry, valueComparator);
            if (currentIntersection.size() > nextSet.size()) {
                // to iterate over whichever is the smaller set
                nextSet.swap(currentIntersection);
            }
            ValueSet::iterator it = currentIntersection.begin();
            while (it != currentIntersection.end()) {
                if (!nextSet.count(*it)) {
                    ValueSet::iterator del = it;
                    ++it;
                    currentIntersection.erase(del);
                } else {
                    ++it;
                }
            }
        }
    }
    return Value(std::vector<Value>(currentIntersection.begin(), currentIntersection.end()));
}

namespace {

Value setIsSubsetHelper(const std::vector<Value>& lhs, const ValueFlatUnorderedSet& rhs) {
    // do not shortcircuit when lhs.size() > rhs.size()
    // because lhs can have redundant entries
    for (std::vector<Value>::const_iterator it = lhs.begin(); it != lhs.end(); ++it) {
        if (!rhs.count(*it)) {
            return Value(false);
        }
    }
    return Value(true);
}

}  // namespace

Value evaluate(const ExpressionSetIsSubset& expr,
               const Document& root,
               Variables* variables,
               const EvaluationContext& ctx) {
    auto& children = expr.getChildren();
    const Value lhs = children[0]->evaluate(root, variables, ctx);

    uassert(17046,
            str::stream() << "both operands of $setIsSubset must be arrays. First "
                          << "argument is of type: " << typeName(lhs.getType()),
            lhs.isArray());

    if (expr.getCachedRhsSet()) {
        return setIsSubsetHelper(lhs.getArray(), *expr.getCachedRhsSet());
    } else {
        const Value rhs = children[1]->evaluate(root, variables, ctx);
        uassert(17042,
                str::stream() << "both operands of $setIsSubset must be arrays. Second "
                              << "argument is of type: " << typeName(rhs.getType()),
                rhs.isArray());

        return setIsSubsetHelper(
            lhs.getArray(),
            arrayToUnorderedSet(rhs, expr.getExpressionContext()->getValueComparator()));
    }
}

Value evaluate(const ExpressionSetUnion& expr,
               const Document& root,
               Variables* variables,
               const EvaluationContext& ctx) {
    ValueSet unionedSet = expr.getExpressionContext()->getValueComparator().makeOrderedValueSet();
    auto& children = expr.getChildren();
    const size_t n = children.size();

    BatchedExpressionMemoryCharger memCharger(expr, ctx);

    for (size_t i = 0; i < n; i++) {
        const Value newEntries = children[i]->evaluate(root, variables, ctx);
        if (newEntries.nullish()) {
            return Value(BSONNULL);
        }

        uassert(17043,
                str::stream() << "All operands of " << expr.getOpName()
                              << " must be arrays. One argument is of type: "
                              << typeName(newEntries.getType()),
                newEntries.isArray());

        // Count all elements including duplicates already in the set, to keep the bulk insert
        // below on the hot path. This overestimates memory for inputs with many duplicates but
        // avoids the ~15% overhead of per-element tracking and insertion.
        size_t newEntriesSize = 0;
        for (const auto& v : newEntries.getArray()) {
            newEntriesSize += v.getApproximateSize();
        }

        memCharger.add(static_cast<int64_t>(newEntriesSize));
        unionedSet.insert(newEntries.getArray().begin(), newEntries.getArray().end());
    }
    memCharger.flush();
    return Value(std::vector<Value>(unionedSet.begin(), unionedSet.end()));
}

namespace {

/*
 * Converts a Value to an array reference. Accepts both arrays and binData vectors.
 * For arrays, borrows directly from the Value (zero-copy). For binData vectors,
 * converts into 'buf' and returns a reference to it.
 */
const std::vector<Value>& toArray(const Value& val,
                                  std::vector<Value>& buf,
                                  std::string_view opName) {
    if (val.isArray()) {
        return val.getArray();
    }
    if (val.getType() == BSONType::binData && val.getBinData().type == BinDataType::Vector) {
        buf = convert_utils::convertBinDataVectorToArray(val);
        return buf;
    }
    uasserted(10413200,
              str::stream() << "Arguments to " << opName
                            << " must be arrays or binData vectors, but found type: "
                            << typeName(val.getType()));
}

using convert_utils::BinDataVectorView;
using convert_utils::dType;
using convert_utils::parseBinDataVector;

/*
 * Read a float from a potentially-unaligned byte pointer. BSON vector storage is
 * little-endian, so on little-endian targets no byte-swap is needed; big-endian
 * targets fall back to the portable reader.
 */
inline float readFloat(const std::byte* p) {
    if constexpr (std::endian::native == std::endian::little) {
        float f;
        std::memcpy(&f, p, sizeof(float));
        return f;
    } else {
        return ConstDataView(reinterpret_cast<const char*>(p)).read<LittleEndian<float>>();
    }
}

/*
 * Apply the padding mask to the last byte of a PACKED_BIT vector.
 */
inline uint8_t maskedByte(const BinDataVectorView& v, int i) {
    auto b = static_cast<uint8_t>(v.data[i]);
    if (i == v.dataLength - 1 && v.padding > 0) {
        b &= static_cast<uint8_t>(0xFF << v.padding);
    }
    return b;
}

/*
 * Algorithms for the dispatcher.
 */
enum class SimilarityAlgorithm { DotProduct, Euclidean, Cosine };

/*
 * Dot product on raw BinData bytes, templated by dtype.
 */
template <dType D>
double calculateDotProductBinData(const BinDataVectorView& v1, const BinDataVectorView& v2) {
    double sum = 0;
    if constexpr (D == dType::FLOAT32) {
        const std::byte* p1 = v1.data;
        const std::byte* p2 = v2.data;
        for (size_t i = 0; i < v1.elementCount; ++i) {
            sum += static_cast<double>(readFloat(p1 + i * sizeof(float))) *
                static_cast<double>(readFloat(p2 + i * sizeof(float)));
        }
    } else if constexpr (D == dType::INT8) {
        const int8_t* p1 = reinterpret_cast<const int8_t*>(v1.data);
        const int8_t* p2 = reinterpret_cast<const int8_t*>(v2.data);
        int64_t isum = 0;
        for (size_t i = 0; i < v1.elementCount; ++i) {
            isum += int64_t{p1[i]} * int64_t{p2[i]};
        }
        sum = static_cast<double>(isum);
    } else {
        static_assert(D == dType::PACKED_BIT);
        for (int i = 0; i < v1.dataLength; ++i) {
            sum += std::popcount(static_cast<uint8_t>(maskedByte(v1, i) & maskedByte(v2, i)));
        }
    }
    return sum;
}

/*
 * Euclidean distance on raw BinData bytes, templated by dtype.
 */
template <dType D>
double calculateEuclideanDistanceBinData(const BinDataVectorView& v1, const BinDataVectorView& v2) {
    double sum = 0;
    if constexpr (D == dType::FLOAT32) {
        const std::byte* p1 = v1.data;
        const std::byte* p2 = v2.data;
        for (size_t i = 0; i < v1.elementCount; ++i) {
            double diff = static_cast<double>(readFloat(p1 + i * sizeof(float))) -
                static_cast<double>(readFloat(p2 + i * sizeof(float)));
            sum += diff * diff;
        }
    } else if constexpr (D == dType::INT8) {
        const int8_t* p1 = reinterpret_cast<const int8_t*>(v1.data);
        const int8_t* p2 = reinterpret_cast<const int8_t*>(v2.data);
        int64_t isum = 0;
        for (size_t i = 0; i < v1.elementCount; ++i) {
            int64_t diff = int64_t{p1[i]} - int64_t{p2[i]};
            isum += diff * diff;
        }
        sum = static_cast<double>(isum);
    } else {
        static_assert(D == dType::PACKED_BIT);
        for (int i = 0; i < v1.dataLength; ++i) {
            sum += std::popcount(static_cast<uint8_t>(maskedByte(v1, i) ^ maskedByte(v2, i)));
        }
    }
    return std::sqrt(sum);
}

/*
 * Cosine similarity on raw BinData bytes, templated by dtype.
 * Single-pass: accumulates dot, mag1, mag2 simultaneously.
 */
template <dType D>
double calculateCosineSimilarityBinData(const BinDataVectorView& v1, const BinDataVectorView& v2) {
    double dot = 0, mag1 = 0, mag2 = 0;
    if constexpr (D == dType::FLOAT32) {
        const std::byte* p1 = v1.data;
        const std::byte* p2 = v2.data;
        for (size_t i = 0; i < v1.elementCount; ++i) {
            double f1 = static_cast<double>(readFloat(p1 + i * sizeof(float)));
            double f2 = static_cast<double>(readFloat(p2 + i * sizeof(float)));
            dot += f1 * f2;
            mag1 += f1 * f1;
            mag2 += f2 * f2;
        }
    } else if constexpr (D == dType::INT8) {
        const int8_t* p1 = reinterpret_cast<const int8_t*>(v1.data);
        const int8_t* p2 = reinterpret_cast<const int8_t*>(v2.data);
        int64_t idot = 0, imag1 = 0, imag2 = 0;
        for (size_t i = 0; i < v1.elementCount; ++i) {
            int64_t a{p1[i]};
            int64_t b{p2[i]};
            idot += a * b;
            imag1 += a * a;
            imag2 += b * b;
        }
        dot = static_cast<double>(idot);
        mag1 = static_cast<double>(imag1);
        mag2 = static_cast<double>(imag2);
    } else {
        static_assert(D == dType::PACKED_BIT);
        for (int i = 0; i < v1.dataLength; ++i) {
            auto b1 = maskedByte(v1, i);
            auto b2 = maskedByte(v2, i);
            dot += std::popcount(static_cast<uint8_t>(b1 & b2));
            mag1 += std::popcount(b1);
            mag2 += std::popcount(b2);
        }
    }
    double magnitudeProduct = std::sqrt(mag1) * std::sqrt(mag2);
    if (magnitudeProduct == 0) {
        return 0;
    }
    return dot / magnitudeProduct;
}

/*
 * Compute the similarity for a given algorithm and dtype.
 */
template <SimilarityAlgorithm Algo, dType D>
double computeSimilarity(const BinDataVectorView& v1, const BinDataVectorView& v2) {
    if constexpr (Algo == SimilarityAlgorithm::DotProduct)
        return calculateDotProductBinData<D>(v1, v2);
    else if constexpr (Algo == SimilarityAlgorithm::Euclidean)
        return calculateEuclideanDistanceBinData<D>(v1, v2);
    else if constexpr (Algo == SimilarityAlgorithm::Cosine)
        return calculateCosineSimilarityBinData<D>(v1, v2);
    MONGO_UNREACHABLE;
}

/*
 * Read a single element from a BinData vector as double, templated by dtype.
 * Since D is a compile-time constant, the compiler fully inlines each specialization.
 */
template <dType D>
inline double readElementAsDouble(const std::byte* data, size_t i);

template <>
inline double readElementAsDouble<dType::FLOAT32>(const std::byte* data, size_t i) {
    return static_cast<double>(readFloat(data + i * sizeof(float)));
}

template <>
inline double readElementAsDouble<dType::INT8>(const std::byte* data, size_t i) {
    return static_cast<double>(static_cast<int8_t>(data[i]));
}

template <>
inline double readElementAsDouble<dType::PACKED_BIT>(const std::byte* data, size_t i) {
    // Per binData vector subtype spec, bits are packed 8 per byte, MSB-first.
    auto byte = static_cast<uint8_t>(data[i / 8]);  // Which byte this bit lives in.
    auto bitPosition = 7 - (i % 8);                 // MSB-first: bit 0 is position 7.
    return static_cast<double>((byte >> bitPosition) & 1);
}

/*
 * Compute similarity between two BinData vectors of different dtypes.
 * D1 is the "wider" dtype (FLOAT32 > INT8 > PACKED_BIT). Both dtype template
 * parameters are compile-time constants, so readElementAsDouble fully inlines.
 */
template <SimilarityAlgorithm Algo, dType D1, dType D2>
double computeCrossDtypeSimilarity(const BinDataVectorView& v1, const BinDataVectorView& v2) {
    if constexpr (Algo == SimilarityAlgorithm::DotProduct) {
        double sum = 0;
        for (size_t i = 0; i < v1.elementCount; ++i) {
            sum += readElementAsDouble<D1>(v1.data, i) * readElementAsDouble<D2>(v2.data, i);
        }
        return sum;
    } else if constexpr (Algo == SimilarityAlgorithm::Euclidean) {
        double sum = 0;
        for (size_t i = 0; i < v1.elementCount; ++i) {
            double diff = readElementAsDouble<D1>(v1.data, i) - readElementAsDouble<D2>(v2.data, i);
            sum += diff * diff;
        }
        return std::sqrt(sum);
    } else if constexpr (Algo == SimilarityAlgorithm::Cosine) {
        double dot = 0, mag1 = 0, mag2 = 0;
        for (size_t i = 0; i < v1.elementCount; ++i) {
            double e1 = readElementAsDouble<D1>(v1.data, i);
            double e2 = readElementAsDouble<D2>(v2.data, i);
            dot += e1 * e2;
            mag1 += e1 * e1;
            mag2 += e2 * e2;
        }
        double magnitudeProduct = std::sqrt(mag1) * std::sqrt(mag2);
        return magnitudeProduct == 0 ? 0.0 : dot / magnitudeProduct;
    }
    MONGO_UNREACHABLE;
}

/*
 * Convert a runtime dType to a compile-time dType template argument and invoke the callable.
 * The callable receives a std::integral_constant<dType, D> whose ::value is constexpr.
 */
template <typename F>
auto dispatchDtype(dType d, F&& f) {
    switch (d) {
        case dType::FLOAT32:
            return f(std::integral_constant<dType, dType::FLOAT32>{});
        case dType::INT8:
            return f(std::integral_constant<dType, dType::INT8>{});
        case dType::PACKED_BIT:
            return f(std::integral_constant<dType, dType::PACKED_BIT>{});
    }
    MONGO_UNREACHABLE;
}

/*
 * Try to compute similarity directly on BinData vectors without conversion to Value arrays.
 * Handles both same-dtype and cross-dtype comparisons. Returns boost::none only if the inputs
 * are not both BinData vectors, signaling the caller to fall back to the conversion path.
 */
template <SimilarityAlgorithm Algo>
boost::optional<double> tryBinDataSimilarity(const Value& val1,
                                             const Value& val2,
                                             std::string_view opName) {
    if (val1.getType() != BSONType::binData || val2.getType() != BSONType::binData) {
        return boost::none;
    }
    auto bd1 = val1.getBinData();
    auto bd2 = val2.getBinData();
    if (bd1.type != BinDataType::Vector || bd2.type != BinDataType::Vector) {
        return boost::none;
    }

    auto view1 = parseBinDataVector(bd1);
    auto view2 = parseBinDataVector(bd2);

    // Empty vectors: dot product = 0, euclidean distance = 0, cosine = 0.
    if (!view1 && !view2) {
        return 0.0;
    }
    // One empty, one non-empty: size mismatch.
    if (!view1 || !view2) {
        uasserted(12325704,
                  str::stream() << "Arguments to " << opName
                                << " must be the same size, but the first is of size "
                                << (view1 ? view1->elementCount : 0)
                                << " and the second is of size "
                                << (view2 ? view2->elementCount : 0));
    }

    uassert(12325705,
            str::stream() << "Arguments to " << opName
                          << " must be the same size, but the first is of size "
                          << view1->elementCount << " and the second is of size "
                          << view2->elementCount,
            view1->elementCount == view2->elementCount);

    if (view1->dtype != view2->dtype) {
        // Normalize: wider dtype first (FLOAT32=2 > INT8=1 > PACKED_BIT=0).
        const auto& [wider, narrower] =
            view1->dtype > view2->dtype ? std::tie(*view1, *view2) : std::tie(*view2, *view1);

        return dispatchDtype(wider.dtype, [&](auto widerDtype) {
            return dispatchDtype(narrower.dtype, [&](auto narrowerDtype) {
                return computeCrossDtypeSimilarity<Algo, widerDtype.value, narrowerDtype.value>(
                    wider, narrower);
            });
        });
    }

    return dispatchDtype(
        view1->dtype, [&](auto dt) { return computeSimilarity<Algo, dt.value>(*view1, *view2); });
}

/*
 * Ensure both arguments to a vector similarity algorithm are arrays or binData vectors
 * of numeric or boolean values of the same size.
 */
void validate(const std::vector<Value>& array1,
              const std::vector<Value>& array2,
              std::string_view opName) {
    uassert(10413202,
            str::stream() << "Arguments to " << opName
                          << " must be the same size, but the first is of size "
                          << std::to_string(array1.size()) << " and the second is of size "
                          << std::to_string(array2.size()),
            array1.size() == array2.size());

    auto numericOrBoolean = [](const std::vector<Value>& arr) {
        return std::all_of(arr.begin(), arr.end(), [](const auto& e) {
            return e.numeric() || e.getType() == BSONType::boolean;
        });
    };

    uassert(10413203,
            str::stream() << "All elements in the first argument to " << opName
                          << " must be numeric or boolean",
            numericOrBoolean(array1));

    uassert(10413204,
            str::stream() << "All elements in the second argument to " << opName
                          << " must be numeric or boolean",
            numericOrBoolean(array2));
}

/*
 * Coerces to double, including boolean values for PACKED_BIT vectors.
 */
double toDouble(const Value& val) {
    if (val.getType() == BSONType::boolean) {
        return val.getBool() ? 1 : 0;
    }
    return val.coerceToDouble();
}

/*
 * Calculate the dot product of array1 and array2.
 */
double calculateDotProduct(const std::vector<Value>& array1, const std::vector<Value>& array2) {
    double sum = 0;
    for (size_t i = 0; i < array1.size(); i++) {
        sum += toDouble(array1[i]) * toDouble(array2[i]);
    }

    return sum;
}

/*
 * Calculate the euclidean product of array1 and array2.
 */
double calculateEuclideanDistance(const std::vector<Value>& array1,
                                  const std::vector<Value>& array2) {
    double sum = 0;
    for (size_t i = 0; i < array1.size(); i++) {
        double diff = toDouble(array1[i]) - toDouble(array2[i]);
        sum += diff * diff;
    }

    return std::sqrt(sum);
}

/*
 * Calculate the magnitude of a vector.
 */
double calculateMagnitude(const std::vector<Value>& vector) {
    double sum = 0;
    for (size_t i = 0; i < vector.size(); ++i) {
        double d = toDouble(vector[i]);
        sum += d * d;
    }
    return std::sqrt(sum);
}

/*
 * Calculate the cosine similarity of array1 and array2.
 */
double calculateCosineSimilarity(const std::vector<Value>& array1,
                                 const std::vector<Value>& array2) {
    const auto magnitudeProduct = calculateMagnitude(array1) * calculateMagnitude(array2);

    // Avoid division by zero.
    if (magnitudeProduct == 0) {
        return 0;
    }

    return calculateDotProduct(array1, array2) / magnitudeProduct;
}

template <SimilarityAlgorithm Algo>
double calculateSimilaritySlowPath(const std::vector<Value>& a, const std::vector<Value>& b) {
    if constexpr (Algo == SimilarityAlgorithm::DotProduct)
        return calculateDotProduct(a, b);
    else if constexpr (Algo == SimilarityAlgorithm::Euclidean)
        return calculateEuclideanDistance(a, b);
    else if constexpr (Algo == SimilarityAlgorithm::Cosine)
        return calculateCosineSimilarity(a, b);
    MONGO_UNREACHABLE;
}

template <SimilarityAlgorithm Algo>
double normalize(double v) {
    if constexpr (Algo == SimilarityAlgorithm::DotProduct)
        return (1 + v) / 2;
    else if constexpr (Algo == SimilarityAlgorithm::Euclidean)
        return 1 / (1 + v);
    else if constexpr (Algo == SimilarityAlgorithm::Cosine)
        return (1 + v) / 2;
    MONGO_UNREACHABLE;
}

/*
 * Evaluate a vector similarity expression. Tries the BinData fast path first; falls back
 * to the conversion-based slow path when the fast path is not applicable.
 */
template <SimilarityAlgorithm Algo>
Value evaluateSimilarity(const ExpressionVectorSimilarity& expr,
                         const Document& root,
                         Variables* variables,
                         const EvaluationContext& ctx) {
    const auto& children = expr.getChildren();
    const Value val1 = children[0]->evaluate(root, variables, ctx);
    const Value val2 = children[1]->evaluate(root, variables, ctx);

    if (val1.nullish() || val2.nullish()) {
        return Value(BSONNULL);
    }

    const auto opName = expr.getOpName();

    // Try the BinData fast path first.
    if (auto result = tryBinDataSimilarity<Algo>(val1, val2, opName)) {
        return Value(expr.isScore() ? normalize<Algo>(*result) : *result);
    }

    // Slow path: convert to arrays.
    std::vector<Value> buf1, buf2;
    const std::vector<Value>& array1 = toArray(val1, buf1, opName);
    const std::vector<Value>& array2 = toArray(val2, buf2, opName);
    validate(array1, array2, opName);
    const auto similarity = calculateSimilaritySlowPath<Algo>(array1, array2);

    return Value(expr.isScore() ? normalize<Algo>(similarity) : similarity);
}

}  // namespace

Value evaluate(const ExpressionSimilarityDotProduct& expr,
               const Document& root,
               Variables* variables,
               const EvaluationContext& ctx) {
    return evaluateSimilarity<SimilarityAlgorithm::DotProduct>(expr, root, variables, ctx);
}

Value evaluate(const ExpressionSimilarityCosine& expr,
               const Document& root,
               Variables* variables,
               const EvaluationContext& ctx) {
    return evaluateSimilarity<SimilarityAlgorithm::Cosine>(expr, root, variables, ctx);
}

Value evaluate(const ExpressionSimilarityEuclidean& expr,
               const Document& root,
               Variables* variables,
               const EvaluationContext& ctx) {
    return evaluateSimilarity<SimilarityAlgorithm::Euclidean>(expr, root, variables, ctx);
}

Value evaluate(const ExpressionSlice& expr,
               const Document& root,
               Variables* variables,
               const EvaluationContext& ctx) {
    auto& children = expr.getChildren();
    const size_t n = children.size();

    Value arrayVal = children[0]->evaluate(root, variables, ctx);
    // Could be either a start index or the length from 0.
    Value arg2 = children[1]->evaluate(root, variables, ctx);

    if (arrayVal.nullish() || arg2.nullish()) {
        return Value(BSONNULL);
    }

    uassert(28724,
            str::stream() << "First argument to $slice must be an array, but is"
                          << " of type: " << typeName(arrayVal.getType()),
            arrayVal.isArray());
    uassert(28725,
            str::stream() << "Second argument to $slice must be a numeric value,"
                          << " but is of type: " << typeName(arg2.getType()),
            arg2.numeric());
    uassert(28726,
            str::stream() << "Second argument to $slice can't be represented as"
                          << " a 32-bit integer: " << arg2.coerceToDouble(),
            arg2.integral());

    const auto& array = arrayVal.getArray();
    size_t start;
    size_t end;

    if (n == 2) {
        // Only count given.
        int count = arg2.coerceToInt();
        start = 0;
        end = array.size();
        if (count >= 0) {
            end = std::min(end, size_t(count));
        } else {
            // Negative count's start from the back. If a abs(count) is greater
            // than the
            // length of the array, return the whole array.
            start = std::max(0, static_cast<int>(array.size()) + count);
        }
    } else {
        // We have both a start index and a count.
        int startInt = arg2.coerceToInt();
        if (startInt < 0) {
            // Negative values start from the back. If a abs(start) is greater
            // than the length
            // of the array, start from 0.
            start = std::max(0, static_cast<int>(array.size()) + startInt);
        } else {
            start = std::min(array.size(), size_t(startInt));
        }

        Value countVal = children[2]->evaluate(root, variables, ctx);

        if (countVal.nullish()) {
            return Value(BSONNULL);
        }

        uassert(28727,
                str::stream() << "Third argument to $slice must be numeric, but "
                              << "is of type: " << typeName(countVal.getType()),
                countVal.numeric());
        uassert(28728,
                str::stream() << "Third argument to $slice can't be represented"
                              << " as a 32-bit integer: " << countVal.coerceToDouble(),
                countVal.integral());
        uassert(28729,
                str::stream() << "Third argument to $slice must be positive: "
                              << countVal.coerceToInt(),
                countVal.coerceToInt() > 0);

        size_t count = size_t(countVal.coerceToInt());
        end = std::min(start + count, array.size());
    }

    return Value(std::vector<Value>(array.begin() + start, array.begin() + end));
}

Value evaluate(const ExpressionSize& expr,
               const Document& root,
               Variables* variables,
               const EvaluationContext& ctx) {
    auto& children = expr.getChildren();
    Value array = children[0]->evaluate(root, variables, ctx);

    uassert(17124,
            str::stream() << "The argument to $size must be an array, but was of type: "
                          << typeName(array.getType()),
            array.isArray());
    return Value::createIntOrLong(array.getArray().size());
}

Value evaluate(const ExpressionZip& expr,
               const Document& root,
               Variables* variables,
               const EvaluationContext& ctx) {
    // Evaluate input values.
    std::vector<std::vector<Value>> inputValues;
    auto& inputs = expr.getInputs();
    inputValues.reserve(inputs.size());

    BatchedExpressionMemoryCharger memCharger(expr, ctx);

    size_t minArraySize = 0;
    size_t maxArraySize = 0;
    for (size_t i = 0; i < inputs.size(); i++) {
        Value evalExpr = inputs[i].get()->evaluate(root, variables, ctx);
        if (evalExpr.nullish()) {
            return Value(BSONNULL);
        }

        uassert(34468,
                str::stream() << expr.getOpName()
                              << " found a non-array expression in input: " << evalExpr.toString(),
                evalExpr.isArray());

        memCharger.add(static_cast<int64_t>(evalExpr.getApproximateSize()));

        inputValues.push_back(evalExpr.getArray());

        size_t arraySize = evalExpr.getArrayLength();

        if (i == 0) {
            minArraySize = arraySize;
            maxArraySize = arraySize;
        } else {
            auto arraySizes = std::minmax({minArraySize, arraySize, maxArraySize});
            minArraySize = arraySizes.first;
            maxArraySize = arraySizes.second;
        }
    }
    Value evaluatedDefaults(std::vector<Value>(inputs.size(), Value(BSONNULL)));

    // If we need default values, evaluate the defaults expression. A nullish result is treated
    // the same as absent defaults, so each missing input element falls back to null.
    if (minArraySize != maxArraySize && expr.getDefaults()) {
        Value evaluated = expr.getDefaults()->get()->evaluate(root, variables, ctx);
        if (!evaluated.nullish()) {
            uassert(10961500,
                    str::stream() << expr.getOpName()
                                  << " defaults must resolve to an array, but the expression "
                                     "evaluated to "
                                  << evaluated.toString(),
                    evaluated.isArray());
            uassert(10961501,
                    "defaults and inputs must have the same length",
                    evaluated.getArrayLength() == inputs.size());
            evaluatedDefaults = evaluated;
        }
    }
    memCharger.add(static_cast<int64_t>(evaluatedDefaults.getApproximateSize()));

    size_t outputLength = expr.getUseLongestLength() ? maxArraySize : minArraySize;

    // The final output array, e.g. [[1, 2, 3], [2, 3, 4]].
    std::vector<Value> output;

    // Used to construct each array in the output, e.g. [1, 2, 3].
    std::vector<Value> outputChild;

    // Track the memory for the output and outputChild vectors. Per-element tracking is
    // unnecessary: large heap-allocated values (strings, arrays, documents) were already
    // accounted for when evaluating inputs and defaults above, and a copy merely bumps
    // their ref-count. Inline scalars are bounded by sizeof(Value) per slot.

    // outputChild memory usage
    memCharger.add(static_cast<int64_t>(inputs.size()) * static_cast<int64_t>(sizeof(Value)));
    // Per-row output memory: one Value slot in the outer vector, one RCVector<Value> heap
    // allocation, and inputs.size() Value slots inside it.
    // Total: outputLength * (sizeof(Value) + sizeof(RCVector<Value>) + inputs.size() *
    // sizeof(Value))
    memCharger.add(static_cast<int64_t>(outputLength) *
                   (static_cast<int64_t>(sizeof(Value) + sizeof(RCVector<Value>)) +
                    static_cast<int64_t>(inputs.size()) * static_cast<int64_t>(sizeof(Value))));
    // Flush here to make sure all memory has been accounted for before reserving the output
    // vectors.
    memCharger.flush();
    output.reserve(outputLength);
    outputChild.reserve(inputs.size());

    for (size_t row = 0; row < outputLength; row++) {
        outputChild.clear();
        for (size_t col = 0; col < inputs.size(); col++) {
            if (inputValues[col].size() > row) {
                // Add the value from the appropriate input array.
                outputChild.push_back(inputValues[col][row]);
            } else {
                // Add the corresponding default value.
                outputChild.push_back(evaluatedDefaults[col]);
            }
        }
        output.push_back(Value(outputChild));
    }

    return Value(std::move(output));
}

}  // namespace exec::expression
}  // namespace mongo
