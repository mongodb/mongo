// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/ce/ce_common.h"

#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonelement_comparator.h"
#include "mongo/bson/bsonelement_comparator_interface.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/dotted_path/dotted_path_support.h"
#include "mongo/db/matcher/path.h"
#include "mongo/db/query/compiler/ce/sampling/ce_multikey_dotted_path_support.h"

#include <algorithm>
#include <concepts>
#include <set>
#include <string>
#include <vector>

#include <boost/optional/optional.hpp>

namespace mongo::ce {

bool SameSizeVectorBSONElementCmp::operator()(const std::vector<BSONElement>& l,
                                              const std::vector<BSONElement>& r) const {
    tassert(11214702, "Vectors must be the same size", l.size() == r.size());

    for (size_t i = 0; i < l.size(); i++) {
        auto cmp = l[i].woCompare(r[i], false, /*comparator=*/nullptr);
        if (cmp != 0) {
            return cmp < 0;
        }
    }
    return false;
}

namespace {
// Comparator that ignores field names, matching the semantics of BSONElementSet
// (BSONElementCmpWithoutField) that countUniqueDocuments() relied on. The comparator must
// outlive any set it backs. It has no dependencies on other objects with static storage
// duration, so it cannot be caught in a static-initialization-order fiasco.
const BSONElementComparator kIgnoreFieldNameComparator{
    BSONElementComparator::FieldNamesMode::kIgnore, nullptr /* stringComparator */};
}  // namespace

BSONObj FieldPathAndEqSemantics::toBSON() const {
    return BSON("path" << path << "isExprEq" << isExprEq);
}


static const BSONObj kNullObj = BSON("" << BSONNULL);
static const BSONElement kNullElt = kNullObj.firstElement();

static const BSONObj kUndefinedObj = BSON("" << BSONUndefined);
static const BSONElement kUndefinedElt = kUndefinedObj.firstElement();

/**
 * Helper for transforming BSONObj instances by projecting down to a set of fields.
 * Provided callback is invoked exactly once, with a vector of projected BSONElements
 * corresponding to the provided fields.
 *
 * Does not unwind arrays.
 */
class NonArrayProjector {
public:
    NonArrayProjector(const std::vector<FieldPathAndEqSemantics>& fields)
        : fields(fields), indexPathIterators(fields.size()) {
        projectedFieldValues.reserve(fields.size());
        for (size_t i = 0; i < fields.size(); ++i) {
            if (!fields[i].isExprEq) {
                // Use MultiKeyDottedPathIterator for fields that need MQL semantics.
                indexPathIterators[i].emplace(fields[i].path);
            }
        }
    }

    /**
     * Invoke the callback with the projected version of the BSONObj.
     *
     * As arrays are not unwound, the callback will be invoked with a single vector of fields.
     */
    void operator()(const BSONObj& doc, std::invocable<std::vector<BSONElement>> auto&& callback) {
        auto assertPlanKilled = [](const std::string& path) {
            uasserted(ErrorCodes::QueryPlanKilled,
                      str::stream() << "query plan killed :: non-array path became "
                                       "multikey while the query "
                                       "was suspended: path="
                                    << path);
        };
        projectedFieldValues.clear();
        for (size_t i = 0; i < fields.size(); ++i) {
            const auto& path = fields[i].path;
            if (auto& iterator = indexPathIterators[i]) {
                projectedFieldValues.push_back(iterator->resetObj(&doc));
                if (iterator->hasNext()) {
                    assertPlanKilled(path);
                }
                continue;
            }

            // These "array behavior" settings ensure we stop and return any arrays we encounter.
            const ElementPath eltPath(path,
                                      ElementPath::LeafArrayBehavior::kNoTraversal,
                                      ElementPath::NonLeafArrayBehavior::kMatchSubpath);
            BSONElementIterator it(&eltPath, doc);
            tassert(
                11158501, "Should always find at least one element at path in document", it.more());

            const auto elt = it.next();
            // If we see a document with an array-valued field, it must have been inserted
            // after planning. Aggregation semantics unwind path accesses through arrays,
            // but this projector does not, so uassert instead of returning an inaccurate
            // estimate.
            if (elt.element().type() == BSONType::array) {
                // TODO(SERVER-132305): This can be removed after we switch to using the
                // PathArrayness api.
                assertPlanKilled(path);
            }

            // Preserve missing for $expr equality.
            projectedFieldValues.push_back(elt.element());
        }

        tassert(11214701,
                "Unexpected number of fields in tuple",
                projectedFieldValues.size() == fields.size());
        callback(projectedFieldValues);
    }

    const std::vector<FieldPathAndEqSemantics>& fields;
    // An iterator per field.
    // Only positions corresponding to fields with !isExprEq are populated.
    std::vector<boost::optional<MultiKeyDottedPathIterator>> indexPathIterators;

    std::vector<BSONElement> projectedFieldValues;
};

/**
 * Helper for transforming BSONObj instances by projecting down to a set of fields, and
 * invoking a provided callback.
 *
 * Unwinds arrays. When an array-valued field is encountered, an instance per element
 * will be emitted.
 *
 * {a: 1, b:[1, 2, 3, 4, 5]} -> (1, 1), (1, 2), (1, 3), (1, 4), (1, 5)
 *
 * This is used to approximate the transformation a multikey index would apply.
 *
 * As multikey indexes only permit a single array-valued index key component for a given document,
 * it is asserted that any provided document meets this expectation. For instance, for input fields
 * of {a, b}:
 *
 * {a:1, b:[1, 2]} -> (1, 1), (1, 2) // Ok
 * {a:[1, 2], b:1} -> (1, 1), (2, 1) // Ok
 * {a:[1, 2], b:[1, 2]} -> XXX // Assertion failure
 *
 * For dotted paths that share an array-valued prefix (e.g. 'a' and 'a.b' when 'a' is an array),
 * the behavior matches BtreeKeyGenerator: each outer array element is visited once, and all field
 * paths are resolved relative to that element. Under regular $eq semantics, scalar elements produce
 * null for any remaining sub-path (e.g. element '1' yields null for 'a.b'); under $expr $eq the
 * remaining sub-path stays missing (EOO). For example, for input fields {a, a.b}:
 *
 * {a:[{b:0}, {b:0}, 1]} -> ({b:0}, 0), ({b:0}, 0), (1, null)
 *
 * Here 'a' and 'a.b' both resolve against the same outer array. The scalar element '1' has no
 * embedded 'b', so 'a.b' yields null for it. This is *not* a parallel-array case; the assertion
 * only fires when two fields resolve to two genuinely distinct arrays.
 */
class ArrayUnwindProjector {
public:
    ArrayUnwindProjector(const std::vector<FieldPathAndEqSemantics>& fields) : _fields(fields) {}

    void operator()(const BSONObj& doc, std::invocable<std::vector<BSONElement>> auto&& callback) {
        // Seed the recursion with the full, still-unresolved paths and an all-null value tuple.
        std::vector<std::string_view> paths(_fields.size());
        for (size_t i = 0; i < _fields.size(); ++i) {
            paths[i] = _fields[i].path;
        }
        _processObj(
            doc, std::move(paths), std::vector<BSONElement>(_fields.size(), kNullElt), callback);
    }

private:
    // Recursively projects 'obj' down to one key tuple per array-element combination, mirroring
    // BtreeKeyGenerator::_getKeysWithArray + _getKeysArrEltFixed.
    //
    // Invariant: for each field 'i', 'paths[i]' is the portion of the path still to be resolved
    // (empty once fully resolved) and 'values[i]' is its value resolved so far. The recursion
    // resolves fields against 'obj' until the first array is hit, then unwinds that array,
    // resolving any remaining path suffixes against each element in a recursive call.
    void _processObj(const BSONObj& obj,
                     std::vector<std::string_view> paths,
                     std::vector<BSONElement> values,
                     std::invocable<std::vector<BSONElement>> auto&& callback) const {
        // Phase 1: resolve each unresolved field against 'obj', stopping at the first array. Fields
        // that hit the same array are correlated and unwound together below.
        BSONElement arrElt;
        std::vector<size_t> arrIdxs;

        for (size_t i = 0; i < _fields.size(); ++i) {
            // An empty path indicates it's fully resolved.
            if (paths[i].empty()) {
                continue;
            }

            // extractElementAtOrArrayAlongDottedPath advances 'p' past the consumed prefix and
            // stops at the first array along the path (if any).
            const char* p = paths[i].data();
            BSONElement elt = bson::extractElementAtOrArrayAlongDottedPath(obj, p);

            if (elt.eoo()) {
                // Path is missing. Under $eq semantics null == missing; under $expr keep the EOO.
                values[i] = _fields[i].isExprEq ? elt : kNullElt;
                paths[i] = {};
            } else if (elt.type() == BSONType::array) {
                // The unwind point. Only one distinct array may be indexed per document, so any
                // other field reaching a *different* array is a genuine parallel-array case.
                uassert(10061118,
                        "Parallel arrays are not supported",
                        arrElt.eoo() || elt.rawdata() == arrElt.rawdata());
                arrElt = elt;
                paths[i] = std::string_view{p};  // remaining suffix after the array
                arrIdxs.push_back(i);
            } else {
                // Scalar (or subobject) leaf value; the field is fully resolved.
                values[i] = elt;
                paths[i] = {};
            }
        }

        // Phase 2 (base case): no array was found, so every field is resolved -- emit one tuple.
        if (arrElt.eoo()) {
            callback(values);
            return;
        }

        // Phase 3: unwind the shared array. For each element, pin terminal fields (those whose
        // remaining path ended at the array) to the element value, then recurse into the element's
        // embedded object to resolve any deeper suffixes. Non-object elements recurse into an empty
        // object, so their remaining suffixes resolve to null.
        auto processElement = [&](const BSONElement& elem) {
            auto pathsCopy = paths;
            auto valuesCopy = values;
            for (size_t i : arrIdxs) {
                if (pathsCopy[i].empty()) {
                    valuesCopy[i] = elem;
                }
            }
            BSONObj sub = elem.type() == BSONType::object ? elem.embeddedObject() : BSONObj{};
            _processObj(sub, std::move(pathsCopy), std::move(valuesCopy), callback);
        };

        BSONObj arrObj = arrElt.embeddedObject();
        if (arrObj.isEmpty()) {
            // Empty array: emit one key with undefined for terminal fields (matching btree
            // behavior).
            processElement(kUndefinedElt);
        } else {
            for (const auto& elem : arrObj) {
                processElement(elem);
            }
        }
    }

    const std::vector<FieldPathAndEqSemantics>& _fields;
};

namespace filter {
/**
 * Check if the provided BSONElement fields fall within `bounds`.
 *
 * Caller must ensure order and number of fields/bounds match.
 *
 * e.g.,
 *
 *  auto filter = forBounds(oil);
 *  if (filter(fields)) {
 *      ...
 *  }
 */
auto forBounds(std::span<const OrderedIntervalList> bounds) {
    std::vector<Interval::Direction> directions;
    directions.reserve(bounds.size());
    for (const auto& oil : bounds)
        directions.push_back(oil.computeDirection());

    return [bounds, directions = std::move(directions)](const std::vector<BSONElement>& fields) {
        for (size_t i = 0; i < fields.size(); ++i) {
            if (!matchesInterval(bounds[i], directions[i], fields[i])) {
                return false;
            }
        }
        return true;
    };
}

/**
 * Filter accepting all provided values.
 */
bool any(const std::vector<BSONElement>&) {
    return true;
}
}  // namespace filter

// TODO SERVER-112198: Compute all NDVs in a single pass over the sample.
KeyCountResult countNDVInner(const std::vector<FieldPathAndEqSemantics>& fields,
                             const std::vector<BSONObj>& docs,
                             auto&& projector,
                             auto&& filter) {
    tassert(11214700, "Field names cannot be empty", !fields.empty());
    std::set<std::vector<BSONElement>, SameSizeVectorBSONElementCmp> distinctValues;
    size_t totalSampleKeys = 0;
    size_t uniqueMatchingKeys = 0;

    for (auto&& doc : docs) {
        projector(doc, [&](const std::vector<BSONElement>& projectedDoc) {
            // When array fields are encountered (if permitted by the projector)
            // each document may produce [1,N] keys, as with a multikey index.
            ++totalSampleKeys;
            if (filter(projectedDoc)) {
                ++uniqueMatchingKeys;
                distinctValues.insert(projectedDoc);
            }
        });
    }
    return {.totalSampleKeys = totalSampleKeys,
            .uniqueMatchingKeys = uniqueMatchingKeys,
            .sampleUniqueKeys = distinctValues.size()};
}

KeyCountResult countNDV(const std::vector<FieldPathAndEqSemantics>& fields,
                        const std::vector<BSONObj>& docs,
                        boost::optional<std::span<const OrderedIntervalList>> bounds) {
    if (bounds) {
        tassert(10061114,
                "Should have the same number of bounds as fields",
                fields.size() == bounds->size());
        return countNDVInner(fields, docs, NonArrayProjector(fields), filter::forBounds(*bounds));
    } else {
        return countNDVInner(fields, docs, NonArrayProjector(fields), filter::any);
    }
}

KeyCountResult countNDVMultiKey(const std::vector<FieldPathAndEqSemantics>& fields,
                                const std::vector<BSONObj>& docs,
                                boost::optional<std::span<const OrderedIntervalList>> bounds) {
    if (bounds) {
        tassert(10061115,
                "Should have the same number of bounds as fields",
                fields.size() == bounds->size());
        return countNDVInner(
            fields, docs, ArrayUnwindProjector(fields), filter::forBounds(*bounds));
    } else {
        return countNDVInner(fields, docs, ArrayUnwindProjector(fields), filter::any);
    }
}

size_t countUniqueDocuments(const std::vector<BSONObj>& docs) {
    const bool sampleHasId = docs.empty() || docs.front().hasField("_id");
    tassert(13598601, "Sample must contain _id to count unique documents", sampleHasId);

    auto uniqueIds = kIgnoreFieldNameComparator.makeBSONEltUnorderedSet();
    uniqueIds.reserve(docs.size());
    for (const auto& doc : docs) {
        uniqueIds.insert(doc["_id"]);
    }
    return uniqueIds.size();
}

bool matchesInterval(const OrderedIntervalList& oil,
                     Interval::Direction direction,
                     BSONElement val) {
    if (oil.intervals.empty()) {
        return false;
    }

    // Binary search for the first interval val is not strictly AHEAD of.
    auto it =
        std::lower_bound(oil.intervals.begin(),
                         oil.intervals.end(),
                         std::make_pair(val, direction),
                         [](const Interval& interval,
                            const std::pair<BSONElement, Interval::Direction>& valAndDirection) {
                             return IndexBoundsChecker::intervalCmp(
                                        interval, valAndDirection.first, valAndDirection.second) ==
                                 IntervalPosition::AHEAD;
                         });

    if (it == oil.intervals.end()) {
        return false;
    }
    return IndexBoundsChecker::intervalCmp(*it, val, direction) == IntervalPosition::WITHIN;
}

}  // namespace mongo::ce
