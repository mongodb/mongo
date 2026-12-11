// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/base/data_type.h"
#include "mongo/base/data_type_endian.h"
#include "mongo/base/data_view.h"
#include "mongo/base/static_assert.h"
#include "mongo/base/status.h"
#include "mongo/base/string_data_comparator.h"
#include "mongo/bson/bson_comparator_interface_base.h"
#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsontypes.h"
#include "mongo/bson/oid.h"
#include "mongo/bson/timestamp.h"
#include "mongo/bson/util/builder.h"
#include "mongo/bson/util/builder_fwd.h"
#include "mongo/platform/compiler.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/bufreader.h"
#include "mongo/util/modules.h"
#include "mongo/util/shared_buffer.h"
#include "mongo/util/string_map.h"

#include <array>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iosfwd>
#include <iterator>
#include <limits>
#include <list>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <boost/none.hpp>
#include <boost/optional/optional.hpp>
#include <fmt/format.h>

[[MONGO_MOD_PUBLIC]];

namespace mongo {

class BSONObjBuilder;

class BSONObjStlIterator;
class ExtendedCanonicalV200Generator;
class ExtendedRelaxedV200Generator;
class LegacyStrictGenerator;

namespace bson_details {
/**
 * Asserts that the element described by `buffer`, `fieldNameSize`, and `valueSize` fits within
 * `buffer`: only the eoo byte is allowed as the final element, and any other element must end
 * before the final eoo byte.
 */
inline void assertElementWithinBuffer(std::span<const char> buffer,
                                      int fieldNameSize,
                                      int valueSize) {
    // Only allow eoo byte at the end of the BSONObj.
    assertBSONOverread(!buffer.empty());
    if (buffer.front() == stdx::to_underlying(BSONType::eoo)) {
        // Check if there's an eoo byte not at the end.
        assertBSONOverread(buffer.size() == 1);
    } else {
        // Non eoo elements must end before the eoo byte.
        const int avail = buffer.size() - (fieldNameSize + 1);
        assertBSONOverread(valueSize < avail);
    }
}
}  // namespace bson_details

/**
 * C++ representation of a "BSON" object -- that is, an extended JSON-style
 * object in a binary representation.
 *
 * See bsonspec.org.
 *
 * A `BSONObj` may be passed cheaply by value, similarly to a `std::shared_ptr`.
 *
 * An atomic refcount is kept in a heap-allocated struct, adjacent to its data.
 * It is safe to copy, destroy, or otherwise access a `BSONObj` object,
 * regardless of whether that object shares ownership of its data with other
 * `BSONObj` objects that might be accessed by other threads.
 *
 * While access to the data pointed to by a `BSONObj` is thread-safe, the
 * `BSONObj` itself is unsynchronized. Multiple threads must not mutate
 * the same `BSONObj` object. For example, changing what a `BSONObj`
 * variable points to (via swap or assignment) would be unsafe.
 *
 * It is required that construction of a BSONObj is performed on data that
 * represents structurally valid BSON. Failure to do so will trigger defensive
 * checks that throw ErrorCodes::BSONInternalError.
 *
 * BSON object format:
 *
 *   <unsigned totalSize> {<byte BSONType><cstring FieldName><Data>}* EOO
 *
 *   totalSize includes itself.
 *
 *   Data:
 *   Bool:      <byte>
 *   EOO:       nothing follows
 *   Undefined: nothing follows
 *   OID:       an OID object
 *   NumberDouble: <double>
 *   NumberInt: <int32>
 *   NumberDecimal: <dec128>
 *   String:    <unsigned32 strsizewithnull><cstring>
 *   Date:      <8bytes>
 *   Regex:     <cstring regex><cstring options>
 *   Object:    a nested object, leading with its entire size, which terminates with EOO.
 *   Array:     same as object
 *   DBRef:     <strlen> <cstring ns> <oid>
 *   DBRef:     a database reference: basically a collection name plus an Object ID
 *   BinData:   <int len> <byte subtype> <byte[len] data>
 *   Code:      a function (not a closure): same format as String.
 *   Symbol:    a language symbol (say a python symbol).  same format as String.
 *   Code With Scope: <total size><String><Object>
 */
class BSONObj {
public:
    /**
     * Tag used to select a constructor overload for buffers the caller guarantees contain
     * structurally valid BSON. In particular:
     *
     * 1. the size prefixes of the object and of every element, including nested objects and
     * arrays, must be consistent with the buffer's bounds;
     * 2. every object and array must end with an EOO byte; and
     * 3. every C-string must be null-terminated.
     *
     * Violating this contract may result in undefined behavior, particularly out-of-bounds reads.
     *
     * IMPORTANT: do not use this unless (1) the calling code provides the needed
     * guarantees, AND (2) you have a good reason (e.g., performance).
     *
     * Pass `skipCheck` rather than constructing this type directly.
     */
    struct TrustedTag {
        explicit constexpr TrustedTag() = default;
    };
    static constexpr TrustedTag skipCheck{};

    struct DefaultSizeTrait {
        constexpr static int MaxSize = BSONObjMaxInternalSize;
    };
    struct LargeSizeTrait {
        constexpr static int MaxSize = BufferMaxSize;
    };

    // Declared in bsonobj_comparator_interface.h.
    class ComparatorInterface;

    /**
     * Operator overloads for relops return a DeferredComparison which can subsequently be evaluated
     * by a BSONObj::ComparatorInterface.
     */
    using DeferredComparison = BSONComparatorInterfaceBase<BSONObj>::DeferredComparison;

    /**
     * Set of rules that dictate the behavior of the comparison APIs.
     */
    using ComparisonRules = BSONComparatorInterfaceBase<BSONObj>::ComparisonRules;
    using ComparisonRulesSet = BSONComparatorInterfaceBase<BSONObj>::ComparisonRulesSet;

    static constexpr char kMinBSONLength = 5;
    static const BSONObj kEmptyObject;

    /**
     * Construct an empty BSONObj -- that is, {}.
     */
    BSONObj() {
        // Little endian ordering here, but that is ok regardless as BSON is spec'd to be
        // little endian external to the system. (i.e. the rest of the implementation of
        // bson, not this part, fails to support big endian)
        _objdata = kEmptyObjectPrototype;
    }

    /**
     * Construct a BSONObj from part of an allocated buffer.
     *
     * The span starts at the object and extends to one past the last byte of the allocated
     * buffer the object may occupy.
     */
    explicit BSONObj(std::span<const char> buffer) : _objdata(buffer.data()) {
        // TODO(SERVER-133681): Remove size traits and move the run time size check out.
        // The span bound already proves the minimum length, so only the upper bound is left.
        const auto size = _checkSpanGetSize(buffer, LargeSizeTrait::MaxSize);
        _checkEoo(size);
    }

    /**
     * Construct a BSONObj from data in the proper format.
     *  Use this constructor when something else owns bsonData's buffer.
     */
    explicit BSONObj(const char* bsonData) : BSONObj(bsonData, DefaultSizeTrait{}) {}

    template <typename Traits>
    BSONObj(const char* bsonData, Traits) : _objdata(bsonData) {
        static_assert(Traits::MaxSize > 0 && Traits::MaxSize <= std::numeric_limits<int>::max(),
                      "BSONObj maximum size must be within possible limits");
        const auto size = objsize();
        if (!isValid<Traits>())
            _throwInvalidSize(size, Traits::MaxSize);
        _checkEoo(size);
    }

    explicit BSONObj(ConstSharedBuffer ownedBuffer)
        : _objdata(ownedBuffer.get() ? ownedBuffer.get() : BSONObj().objdata()),
          _ownedBuffer(std::move(ownedBuffer)) {
        if (_ownedBuffer.get()) {
            const auto size =
                _checkSpanGetSize({_objdata, _ownedBuffer.capacity()}, LargeSizeTrait::MaxSize);
            _checkEoo(size);
        }
    }

    BSONObj(TrustedTag, std::span<const char> buffer) : _objdata(buffer.data()) {
        if (!isValid<LargeSizeTrait>()) {
            const auto size = objsize();
            _throwInvalidSize(size, LargeSizeTrait::MaxSize);
        }
        if constexpr (kDebugBuild) {
            const auto size = _checkSpanGetSize(buffer, LargeSizeTrait::MaxSize);
            _checkEoo(size);
        }
    }

    template <typename Traits>
    BSONObj(TrustedTag, const char* bsonData, Traits) : _objdata(bsonData) {
        static_assert(Traits::MaxSize > 0 && Traits::MaxSize <= std::numeric_limits<int>::max(),
                      "BSONObj maximum size must be within possible limits");
        const auto size = objsize();
        if (!isValid<Traits>())
            _throwInvalidSize(size, Traits::MaxSize);
        if constexpr (kDebugBuild) {
            _checkEoo(size);
        }
    }

    BSONObj(TrustedTag, ConstSharedBuffer ownedBuffer)
        : _objdata(ownedBuffer.get() ? ownedBuffer.get() : BSONObj().objdata()),
          _ownedBuffer(std::move(ownedBuffer)) {
        if constexpr (kDebugBuild) {
            if (_ownedBuffer.get()) {
                const auto size =
                    _checkSpanGetSize({_objdata, _ownedBuffer.capacity()}, LargeSizeTrait::MaxSize);
                _checkEoo(size);
            }
        }
    }

    /**
     * Move construct a BSONObj
     */
    BSONObj(BSONObj&& other) noexcept
        : _objdata(std::move(other._objdata)), _ownedBuffer(std::move(other._ownedBuffer)) {
        other._objdata = BSONObj()._objdata;  // To return to an empty state.
        dassert(!other.isOwned());
    }

    // The explicit move constructor above will inhibit generation of the copy ctor, so
    // explicitly request the default implementation.

    /**
     * Copy construct a BSONObj.
     */
    BSONObj(const BSONObj&) = default;

    /**
     * Provide assignment semantics. We use the value taking form so that we can use copy
     * and swap, and consume both lvalue and rvalue references.
     */
    BSONObj& operator=(BSONObj otherCopy) noexcept {
        this->swap(otherCopy);
        return *this;
    }

    /**
     * Swap this BSONObj with 'other'
     */
    void swap(BSONObj& other) noexcept {
        using std::swap;
        swap(_objdata, other._objdata);
        swap(_ownedBuffer, other._ownedBuffer);
    }

    /**
       A BSONObj can use a buffer it "owns" or one it does not.

       OWNED CASE
       If the BSONObj owns the buffer, the buffer can be shared among several BSONObj's (by
       assignment). In this case the buffer is basically implemented as a shared_ptr.
       Since BSONObj's are typically immutable, this works well.

       UNOWNED CASE
       A BSONObj can also point to BSON data in some other data structure it does not "own" or free
       later. For example, in a memory mapped file.  In this case, it is important the original data
       stays in scope for as long as the BSONObj is in use.  If you think the original data may go
       out of scope, call BSONObj::getOwned() to promote your BSONObj to having its own copy.

       On a BSONObj assignment, if the source is unowned, both the source and dest will have unowned
       pointers to the original buffer after the assignment.

       If you are not sure about ownership but need the buffer to last as long as the BSONObj, call
       getOwned().  getOwned() is a no-op if the buffer is already owned.  If not already owned, a
       malloc and memcpy will result.

       Most ways to create BSONObj's create 'owned' variants.  Unowned versions can be created with:
       (1) specifying true for the ifree parameter in the constructor
       (2) calling BSONObjBuilder::done().  Use BSONObjBuilder::obj() to get an owned copy
       (3) retrieving a subobject retrieves an unowned pointer into the parent BSON object

       @return true if this is in owned mode
    */
    bool isOwned() const {
        return bool(_ownedBuffer);
    }

    /**
     * Share ownership with another object.
     *
     * It is the callers responsibility to ensure that the other object is owned and contains the
     * data this BSONObj is viewing. This can happen if this is a subobject or sibling object
     * contained in a larger buffer.
     */
    BSONObj& shareOwnershipWith(ConstSharedBuffer buffer) & {
        invariant(buffer);
        _ownedBuffer = std::move(buffer);
        // Sharing ownership using a buffer from an already constructed BSONObj.
        if constexpr (kDebugBuild) {
            _checkEoo(objsize());
        }
        return *this;
    }
    BSONObj& shareOwnershipWith(const BSONObj& other) & {
        auto buffer = other.sharedBuffer();
        invariant(buffer);
        _ownedBuffer = std::move(buffer);
        return *this;
    }
    BSONObj&& shareOwnershipWith(ConstSharedBuffer buffer) && {
        return std::move(shareOwnershipWith(std::move(buffer)));
    }
    BSONObj&& shareOwnershipWith(const BSONObj& other) && {
        return std::move(shareOwnershipWith(other));
    }

    const ConstSharedBuffer& sharedBuffer() const {
        invariant(isOwned());
        return _ownedBuffer;
    }

    ConstSharedBuffer releaseSharedBuffer() {
        invariant(isOwned());
        BSONObj sink = std::move(*this);  // Leave *this in a valid moved-from state.
        return std::move(sink._ownedBuffer);
    }

    /**
     * If the data buffer is under the control of this BSONObj, return it.
     * Else return an owned copy.
     */
    BSONObj getOwned() const;

    /**
     * Returns an owned copy of the given BSON object.
     */
    static BSONObj getOwned(const BSONObj& obj);

    /**
     * @return a new full (and owned) copy of the object.
     */
    BSONObj copy() const;

    /**
     * If the data buffer is not under the control of this BSONObj, allocate
     * a separate copy and make this object a fully owned one.
     */
    void makeOwned();

    enum class RedactLevel : int8_t { all, encryptedAndSensitive, sensitiveOnly };

    /**
     * @return a new full (and owned) redacted copy of the object.
     */
    BSONObj redact(
        RedactLevel level = RedactLevel::all,
        std::function<std::string(const BSONElement&)> fieldNameRedactor = nullptr) const;

    /**
     * Readable representation of a BSON object in an extended JSON-style notation.
     * This is an abbreviated representation which might be used for logging.
     */
    enum { maxToStringRecursionDepth = 100 };

    std::string toString(bool redactValues = false) const;
    void toString(StringBuilder& s,
                  bool isArray = false,
                  bool full = false,
                  bool redactValues = false,
                  int depth = 0) const;

    /**
     * Properly formatted JSON string.
     * @param pretty if true we try to add some lf's and indentation
     */
    std::string jsonString(JsonStringFormat format = ExtendedCanonicalV2_0_0,
                           int pretty = 0,
                           bool isArray = false,
                           size_t writeLimit = 0,
                           BSONObj* outTruncationResult = nullptr) const;

    BSONObj jsonStringBuffer(JsonStringFormat format,
                             int pretty,
                             bool isArray,
                             fmt::memory_buffer& buffer,
                             size_t writeLimit = 0) const;

    [[MONGO_MOD_PRIVATE]] BSONObj jsonStringGenerator(
        ExtendedCanonicalV200Generator const& generator,
        int pretty,
        bool isArray,
        fmt::memory_buffer& buffer,
        size_t writeLimit = 0) const;
    [[MONGO_MOD_PRIVATE]] BSONObj jsonStringGenerator(ExtendedRelaxedV200Generator const& generator,
                                                      int pretty,
                                                      bool isArray,
                                                      fmt::memory_buffer& buffer,
                                                      size_t writeLimit = 0) const;
    [[MONGO_MOD_PRIVATE]] BSONObj jsonStringGenerator(LegacyStrictGenerator const& generator,
                                                      int pretty,
                                                      bool isArray,
                                                      fmt::memory_buffer& buffer,
                                                      size_t writeLimit = 0) const;

    /**
     * Add specific field to the end of the object if it did not exist, otherwise replace it
     * preserving original field order. Returns newly built object. Returns copy of this for empty
     * field.
     */
    BSONObj addField(const BSONElement& field) const;

    /**
     * Merges the specified 'fields' from the 'from' object into the current BSON and returns the
     * merged object. If the 'fields' is not specified, all the fields from the 'from' object are
     * merged.
     *
     * Note that if the original object already has a particular field, then the field will be
     * replaced.
     */
    BSONObj addFields(const BSONObj& from,
                      const boost::optional<StringDataSet>& fields = boost::none) const;

    /**
     * Remove specified field and return a new object with the remaining fields.
     * slowish as builds a full new object
     */
    BSONObj removeField(std::string_view name) const;

    /**
     * Remove specified fields and return a new object with the remaining fields.
     */
    BSONObj removeFields(const StringDataSet& fields) const;

    /**
     * Returns # of top level fields in the object
     * note: iterates to count the fields
     */
    int nFields() const;

    /**
     * Returns a 'Container' populated with the field names of the object.
     */
    template <class Container>
    Container getFieldNames() const;

    /**
     * Get the field of the specified name. eoo() is true on the returned
     * element if not found.
     *
     * BSONElement will point to data which may only be owned by `this`.
     * Thus, this BSONObj must outlive the returned BSONElement, hence the lifetime bound
     * annotation.
     */
    BSONElement getField(std::string_view name) const MONGO_COMPILER_LIFETIME_BOUND;

    /**
     * Get several fields at once. This is faster than separate getField() calls as the size of
     * elements iterated can then be calculated only once each.
     */
    template <size_t N>
    void getFields(const std::array<std::string_view, N>& fieldNames,
                   std::array<BSONElement, N>* fields) const;


    /**
     * Get the field of the specified name. eoo() is true on the returned
     * element if not found.
     */
    BSONElement operator[](std::string_view field) const {
        return getField(field);
    }

    BSONElement operator[](int field) const {
        if (field < 0)
            return BSONElement();
        return getField(ItoA(field));
    }

    /**
     * @return true if field exists
     */
    bool hasField(std::string_view name) const {
        return !getField(name).eoo();
    }
    /**
     * @return true if field exists
     */
    bool hasElement(std::string_view name) const {
        return hasField(name);
    }

    /**
     * Looks up the element with the given 'name'. If the element is a string,
     * returns it as a std::string_view. Otherwise returns an empty std::string_view.
     */
    std::string_view getStringField(std::string_view name) const;

    /**
     * @return subobject of the given name
     */
    BSONObj getObjectField(std::string_view name) const;

    /**
     * @return INT_MIN if not present - does some type conversions
     */
    int getIntField(std::string_view name) const;

    /**
     * @return false if not present
     * @see BSONElement::trueValue()
     */
    bool getBoolField(std::string_view name) const;

    /**
     * @param pattern a BSON obj indicating a set of (un-dotted) field
     * names.  Element values are ignored.
     * @return a BSON obj constructed by taking the elements of this obj
     * that correspond to the fields in pattern. Field names of the
     * returned object are replaced with the empty string. If field in
     * pattern is missing, it is omitted from the returned object.
     *
     * Example: if this = {a : 4 , b : 5 , c : 6})
     *   this.extractFieldsUnDotted({a : 1 , c : 1}) -> {"" : 4 , "" : 6 }
     *   this.extractFieldsUnDotted({b : "blah"}) -> {"" : 5}
     */
    BSONObj extractFieldsUndotted(const BSONObj& pattern) const;
    void extractFieldsUndotted(BSONObjBuilder* b, const BSONObj& pattern) const;

    BSONObj filterFieldsUndotted(const BSONObj& filter, bool inFilter) const;
    void filterFieldsUndotted(BSONObjBuilder* b, const BSONObj& filter, bool inFilter) const;

    /**
     * arrays are bson objects with numeric and increasing field names
     * @return true if field names are numeric and increasing
     */
    [[MONGO_MOD_USE_REPLACEMENT("this almost certainly is not what you want; contact us if it is")]]
    bool couldBeArray() const;

    /**
     * @return the raw data of the object
     */
    const char* objdata() const {
        return _objdata;
    }

    /**
     * @return total size of the BSON object in bytes
     */
    int objsize() const {
        return ConstDataView(objdata()).read<LittleEndian<int>>();
    }

    /**
     * performs a cursory check on the object's size only.
     */
    template <typename Traits = DefaultSizeTrait>
    bool isValid() const {
        static_assert(Traits::MaxSize > 0 && Traits::MaxSize <= std::numeric_limits<int>::max(),
                      "BSONObj maximum size must be within possible limits");
        int x = objsize();
        return x >= kMinBSONLength && x <= BufferMaxSize;
    }

    /**
     * Validates that the element is okay to be stored in a collection.
     * Recursively validates children.
     */
    Status storageValidEmbedded() const;

    /**
     * @return true if object is empty -- i.e.,  {}
     */
    bool isEmpty() const {
        return objsize() <= kMinBSONLength;
    }

    /**
     * Whether this BSONObj is the "empty prototype" special case.
     */
    bool isEmptyPrototype() const {
        return _objdata == kEmptyObjectPrototype;
    }

    /**
     * Alternative output format
     */
    std::string hexDump() const;

    //
    // Comparison API.
    //
    // BSONObj instances can be compared either using woCompare() or via operator overloads. Most
    // callers should prefer operator overloads. Note that the operator overloads return a
    // DeferredComparison, which must be subsequently evaluated by a BSONObj::ComparatorInterface.
    // See bsonobj_comparator_interface.h for details.
    //

    /**
     * Compares two BSON Objects using the rules specified by 'rules', 'comparator' for
     * string comparisons, and 'o' for ascending vs. descending ordering.
     *
     * Returns <0 if 'this' is less than 'obj'.
     *         >0 if 'this' is greater than 'obj'.
     *          0 if 'this' is equal to 'obj'.
     */
    int woCompare(const BSONObj& r,
                  const Ordering& o,
                  ComparisonRulesSet rules = ComparisonRules::kConsiderFieldName,
                  const StringDataComparator* comparator = nullptr) const;

    int woCompare(const BSONObj& r,
                  const BSONObj& ordering = BSONObj(),
                  ComparisonRulesSet rules = ComparisonRules::kConsiderFieldName,
                  const StringDataComparator* comparator = nullptr) const;

    DeferredComparison operator<(const BSONObj& other) const {
        return DeferredComparison(DeferredComparison::Type::kLT, *this, other);
    }

    DeferredComparison operator<=(const BSONObj& other) const {
        return DeferredComparison(DeferredComparison::Type::kLTE, *this, other);
    }

    DeferredComparison operator>(const BSONObj& other) const {
        return DeferredComparison(DeferredComparison::Type::kGT, *this, other);
    }

    DeferredComparison operator>=(const BSONObj& other) const {
        return DeferredComparison(DeferredComparison::Type::kGTE, *this, other);
    }

    DeferredComparison operator==(const BSONObj& other) const {
        return DeferredComparison(DeferredComparison::Type::kEQ, *this, other);
    }

    DeferredComparison operator!=(const BSONObj& other) const {
        return DeferredComparison(DeferredComparison::Type::kNE, *this, other);
    }

    /**
     * Returns true if 'this' is a prefix of otherObj- in other words if otherObj contains the same
     * field names and field vals in the same order as 'this', plus optionally some additional
     * elements.
     *
     * All comparisons between elements are made using 'eltCmp'.
     */
    bool isPrefixOf(const BSONObj& otherObj, const BSONElement::ComparatorInterface& eltCmp) const;

    /**
     * @param otherObj
     * @return returns true if the list of field names in 'this' is a prefix
     * of the list of field names in otherObj.  Similar to 'isPrefixOf',
     * but ignores the field values and only looks at field names.
     */
    bool isFieldNamePrefixOf(const BSONObj& otherObj) const;

    /**
     * This is "shallow equality" -- ints and doubles won't match.  for a
     * deep equality test use woCompare (which is slower).
     */
    bool binaryEqual(const BSONObj& r) const {
        int os = objsize();
        if (os == r.objsize()) {
            return (os == 0 || memcmp(objdata(), r.objdata(), os) == 0);
        }
        return false;
    }

    /**
     * @return first field of the object
     */
    BSONElement firstElement() const {
        return BSONElement(std::span{objdata() + 4, _end()});
    }

    /**
     * faster than firstElement().fieldName() - for the first element we can easily find the
     * fieldname without computing the element size.
     */
    const char* firstElementFieldName() const {
        const char* p = objdata() + 4;
        return *p == stdx::to_underlying(BSONType::eoo) ? "" : p + 1;
    }

    std::string_view firstElementFieldNameStringData() const {
        auto const elementBegin = objdata() + 4;
        auto fieldNameSize = BSONElement::fieldNameSizeFromBuffer(std::span{elementBegin, _end()});
        return std::string_view(elementBegin + 1, fieldNameSize == 0 ? 0 : fieldNameSize - 1);
    }

    BSONType firstElementType() const {
        const char* p = objdata() + 4;
        return BSONType(*p);
    }

    /**
     * Return a version of this object where top level elements of
     * MinKey and MaxKey type are replaced with EJSON-like objects.
     */
    [[MONGO_MOD_USE_REPLACEMENT("move this code to data_movement")]] BSONObj clientReadable() const;

    static BSONObj stripFieldNames(const BSONObj& obj);

    bool hasFieldNames() const;

    /**
     * add all elements of the object to the specified vector
     */
    void elems(std::vector<BSONElement>&) const;
    /**
     * add all elements of the object to the specified list
     */
    void elems(std::list<BSONElement>&) const;

    friend class BSONObjIterator;
    friend class BSONObjStlIterator;
    typedef BSONObjStlIterator iterator;
    typedef BSONObjStlIterator const_iterator;

    /**
     * These enable range-based for loops over BSONObjs:
     *
     *      for (BSONElement elem : BSON("a" << 1 << "b" << 2)) {
     *          ... // Do something with elem
     *      }
     *
     * You can also loop over a bson object as-if it were a map<std::string_view, BSONElement>:
     *
     *      for (auto [fieldName, elem] : BSON("a" << 1 << "b" << 2)) {
     *          ... // Do something with fieldName and elem
     *      }
     */
    iterator begin() const;
    iterator end() const;

    void appendSelfToBufBuilder(BufBuilder& b) const {
        MONGO_verify(objsize());
        b.appendBuf(objdata(), objsize());
    }

    template <typename T>
    bool coerceVector(std::vector<T>* out) const;

    /// members for Sorter
    struct SorterDeserializeSettings {};  // unused
    void serializeForSorter(BufBuilder& buf) const {
        buf.appendBuf(objdata(), objsize());
    }
    static BSONObj deserializeForSorter(BufReader& buf, const SorterDeserializeSettings&) {
        const int size = buf.peek<LittleEndian<int>>();
        const void* ptr = buf.skip(size);
        return BSONObj(static_cast<const char*>(ptr));
    }
    int memUsageForSorter() const {
        // TODO consider ownedness?
        return sizeof(BSONObj) + objsize();
    }

    ConstDataRange asDataRange() const {
        return ConstDataRange(objdata(), objsize());
    }

    Status validateBSONObjSize(int maxSize = BSONObjMaxInternalSize) const {
        if (objsize() > maxSize) {
            return Status{ErrorCodes::BSONObjectTooLarge,
                          fmt::format("Size {} exceeds maximum {}", objsize(), maxSize)};
        }
        return Status::OK();
    }

private:
    static constexpr char kEmptyObjectPrototype[] = {/*size*/ kMinBSONLength, 0, 0, 0, /*eoo*/ 0};

    template <typename Generator>
    BSONObj _jsonStringGenerator(const Generator& g,
                                 int pretty,
                                 bool isArray,
                                 fmt::memory_buffer& buffer,
                                 size_t writeLimit) const;

    void _throwInvalidSize(int size, int maxSize) const;

    void _validateUnownedSize(int size) const;

    bool _isEooAt(int index) const {
        return static_cast<BSONType>(static_cast<signed char>(_objdata[index])) == BSONType::eoo;
    }

    void _checkEoo(int size) const {
        // Casting mimics type extraction in BSONElement::type().
        bson_details::assertBSONOverread(_isEooAt(size - 1));
    }

    const char* _end() const {
        return objdata() + objsize();
    }

    int _checkSpanGetSize(std::span<const char> buffer, int maxSize) const {
        bson_details::assertBSONOverread(buffer.size() >= static_cast<size_t>(kMinBSONLength));
        const int size = objsize();
        bson_details::assertBSONOverread(size >= static_cast<int>(kMinBSONLength) &&
                                         static_cast<size_t>(size) <= buffer.size());
        // size <= buffer.size() does not cap the object: the span can be larger than
        // BufferMaxSize. The minimum length was already checked above.
        if (MONGO_unlikely(size > maxSize)) {
            _throwInvalidSize(size, maxSize);
        }
        return size;
    }

    const char* _objdata;
    ConstSharedBuffer _ownedBuffer;
};

/**
 * An stl-compatible forward iterator over the elements of a BSONObj.
 *
 * The BSONObj must stay in scope for the duration of the iterator's execution.
 */
class BSONObjStlIterator {
public:
    using iterator_category = std::forward_iterator_tag;
    using difference_type = ptrdiff_t;
    using value_type = BSONElement;
    using pointer = const BSONElement*;
    using reference = const BSONElement&;

    /**
     * All default constructed iterators are equal to each other.
     * They are in a dereferencable state, and return an EOO BSONElement.
     * They must not be incremented.
     */
    BSONObjStlIterator() = default;

    /**
     * Constructs an iterator pointing to the first element in obj or EOO if it is empty.
     */
    explicit BSONObjStlIterator(const BSONObj& obj) {
        _end = obj._end();
        _advanceTo(obj.objdata() + sizeof(int32_t));
    }

    /**
     * Returns an iterator pointing to the EOO element in obj.
     */
    static BSONObjStlIterator endOf(const BSONObj& obj) {
        const char* eooPtr = obj._end() - 1;
        auto eooElem = BSONElement(std::span{eooPtr, 1}, 0, BSONElement::TrustedInitTag{});
        dassert(eooElem.eoo());  // This is checked in the BSONObj constructor.
        return BSONObjStlIterator(eooElem, obj._end());
    }

    /**
     * pre-increment
     */
    MONGO_COMPILER_ALWAYS_INLINE BSONObjStlIterator& operator++() {
        _advanceTo(_cur._data + _curValueSize + 1 + _cur._fieldNameSize);
        return *this;
    }

    /**
     * post-increment
     */
    MONGO_COMPILER_ALWAYS_INLINE BSONObjStlIterator operator++(int) {
        BSONObjStlIterator oldPos = *this;
        ++*this;
        return oldPos;
    }

    const BSONElement& operator*() const {
        return _cur;
    }
    const BSONElement* operator->() const {
        return &_cur;
    }

    friend bool operator==(const BSONObjStlIterator& lhs, const BSONObjStlIterator& rhs) {
        return lhs._cur.rawdata() == rhs._cur.rawdata();
    }
    friend bool operator!=(const BSONObjStlIterator& lhs, const BSONObjStlIterator& rhs) {
        return !(lhs == rhs);
    }

private:
    explicit BSONObjStlIterator(BSONElement elem, const char* end) : _cur(elem), _end(end) {}

    /**
     * Positions the iterator at the element starting at `start`, updating _cur and _curValueSize.
     */
    MONGO_COMPILER_ALWAYS_INLINE void _advanceTo(const char* start) {
        std::span buffer{start, _end};
        // If the iterator passes end, empty buffer detection in fieldNameSizeFromBuffer
        // will trigger.
        auto fieldNameSize = BSONElement::fieldNameSizeFromBuffer(buffer);
        auto valueSize = BSONElement::valueSizeFromBuffer(buffer, fieldNameSize);
        bson_details::assertElementWithinBuffer(buffer, fieldNameSize, valueSize);
        _cur = BSONElement(buffer, fieldNameSize, BSONElement::TrustedInitTag{});
        _curValueSize = valueSize;
    }

    BSONElement _cur;
    int _curValueSize = 0;
    const char* _end = nullptr;
};

MONGO_STATIC_ASSERT(std::is_nothrow_move_constructible_v<BSONObj>);
MONGO_STATIC_ASSERT(std::is_nothrow_move_assignable_v<BSONObj>);

std::ostream& operator<<(std::ostream& s, const BSONObj& o);
std::ostream& operator<<(std::ostream& s, const BSONElement& e);

StringBuilder& operator<<(StringBuilder& s, const BSONObj& o);
StringBuilder& operator<<(StringBuilder& s, const BSONElement& e);

inline void swap(BSONObj& l, BSONObj& r) noexcept {
    l.swap(r);
}

struct BSONArray : BSONObj {
    // Don't add anything other than forwarding constructors!!!
    BSONArray() = default;
    explicit BSONArray(const BSONObj& obj) : BSONObj(obj) {}
};

/**
 * Non-STL iterator for a BSONObj
 *
 * For simple loops over BSONObj, do this instead: for (auto&& elem : obj) { ... }
 *
 * Note each BSONObj ends with an EOO element.
 * For iterator over an empty object, `more() == false`, and `next().eoo() == true`.
 *
 * The BSONObj must stay in scope for the duration of the iterator's execution.
 */
class BSONObjIterator {
public:
    /**
     * Create an iterator for a BSON object.
     */
    explicit BSONObjIterator(const BSONObj& jso) {
        int sz = jso.objsize();
        if (MONGO_unlikely(sz < static_cast<int>(BSONObj::kMinBSONLength))) {
            _pos = _eoo = nullptr;
            return;
        }
        _pos = jso.objdata() + 4;
        _eoo = jso.objdata() + sz - 1;
    }

    BSONObjIterator(const char* start, const char* end) {
        _pos = start + 4;
        _eoo = end - 1;
    }

    /**
     * Advance '_pos' by currentElement.size(). The element passed in must be equivalent to the
     * current element '_pos' is at.
     */
    void advance(const BSONElement& currentElement) {
        dassert(BSONElement(std::span{_pos, _eoo + 1}).size() == currentElement.size());
        _pos += currentElement.size();
    }

    /**
     * Return true if the current element is equal to 'otherElement'.
     */
    bool currentElementBinaryEqual(const BSONElement& otherElement) {
        auto sz = otherElement.size();
        return sz <= (_eoo - _pos) && memcmp(otherElement.rawdata(), _pos, sz) == 0;
    }

    /**
     * @return true if more elements exist to be enumerated.
     */
    bool more() const {
        return _pos < _eoo;
    }

    MONGO_COMPILER_ALWAYS_INLINE BSONElement next() {
        // Ensure we're creating a valid span.
        bson_details::assertBSONOverread(_pos && _pos <= _eoo);
        auto buffer = std::span{_pos, _eoo + 1};
        auto fieldNameSize = BSONElement::fieldNameSizeFromBuffer(buffer);
        auto valueSize = BSONElement::valueSizeFromBuffer(buffer, fieldNameSize);

        bson_details::assertElementWithinBuffer(buffer, fieldNameSize, valueSize);
        _pos += fieldNameSize + 1 + valueSize;
        return BSONElement(buffer, fieldNameSize, BSONElement::TrustedInitTag{});
    }

    /**
     * pre-increment
     */
    BSONObjIterator& operator++() {
        next();
        return *this;
    }

    /**
     * post-increment
     */
    BSONObjIterator operator++(int) {
        BSONObjIterator oldPos = *this;
        next();
        return oldPos;
    }

    BSONElement operator*() {
        // Ensure we're creating a valid span.
        bson_details::assertBSONOverread(_pos && _pos <= _eoo);
        std::span buffer{_pos, _eoo + 1};
        auto fieldNameSize = BSONElement::fieldNameSizeFromBuffer(buffer);
        auto valueSize = BSONElement::valueSizeFromBuffer(buffer, fieldNameSize);

        bson_details::assertElementWithinBuffer(buffer, fieldNameSize, valueSize);
        return BSONElement(buffer, fieldNameSize, BSONElement::TrustedInitTag{});
    }

    bool operator==(const BSONObjIterator& other) {
        dassert(_eoo == other._eoo);
        return _pos == other._pos;
    }

    bool operator!=(const BSONObjIterator& other) {
        return !(*this == other);
    }

private:
    const char* _pos;
    const char* _eoo;
};

/**
 * Base class implementing ordered iteration through BSONElements.
 */
class BSONIteratorSorted {
public:
    bool more() {
        return _cur < static_cast<int>(_fields.size());
    }

    BSONElement next() {
        if (_cur < static_cast<int>(_fields.size())) {
            const auto& fieldName = _fields.at(_cur++);
            return BSONElement(std::span{fieldName.data() - 1, _bufferEnd},
                               fieldName.size() + 1,  // Add null terminator
                               BSONElement::TrustedInitTag{});
        }

        return BSONElement();
    }

protected:
    class FieldNameCmp;
    BSONIteratorSorted(const BSONObj& o, const FieldNameCmp& cmp);
    BSONIteratorSorted(const BSONIteratorSorted&) = delete;
    BSONIteratorSorted& operator=(const BSONIteratorSorted&) = delete;

private:
    std::vector<std::string_view> _fields;
    int _cur;
    const char* _bufferEnd;
};

/**
 * Provides iteration of a BSONObj's BSONElements in lexical field order.
 */
class BSONObjIteratorSorted : public BSONIteratorSorted {
public:
    BSONObjIteratorSorted(const BSONObj& object);
};

/**
 * Provides iteration of a BSONArray's BSONElements in numeric field order.
 * The elements of a bson array should always be numerically ordered by field name, but this
 * implementation re-sorts them anyway.
 */
class BSONArrayIteratorSorted : public BSONIteratorSorted {
public:
    BSONArrayIteratorSorted(const BSONArray& array);
};

inline BSONObj::iterator BSONObj::begin() const {
    return BSONObj::iterator(*this);
}
inline BSONObj::iterator BSONObj::end() const {
    return BSONObj::iterator::endOf(*this);
}

template <>
struct DataType::Handler<BSONObj> {
    static Status load(BSONObj* bson,
                       const char* ptr,
                       size_t length,
                       size_t* advanced,
                       std::ptrdiff_t debug_offset) noexcept try {
        auto temp = BSONObj(std::span{ptr, length});
        auto len = temp.objsize();
        if (bson) {
            *bson = std::move(temp);
        }
        if (advanced) {
            *advanced = len;
        }
        return Status::OK();
    } catch (const DBException& e) {
        return e.toStatus();
    }

    static Status store(const BSONObj& bson,
                        char* ptr,
                        size_t length,
                        size_t* advanced,
                        std::ptrdiff_t debug_offset) noexcept;

    static BSONObj defaultConstruct() {
        return BSONObj();
    }
};

template <size_t N>
inline void BSONObj::getFields(const std::array<std::string_view, N>& fieldNames,
                               std::array<BSONElement, N>* fields) const {
    std::bitset<N> foundFields;
    for (auto&& el : *this) {
        auto fieldName = el.fieldNameStringData();
        for (std::size_t i = 0; i < N; ++i) {
            if (!foundFields.test(i) && (fieldNames[i] == fieldName)) {
                (*fields)[i] = std::move(el);
                foundFields.set(i);
                break;
            }
        }
        if (foundFields.all())
            break;
    }
}

template <class Container>
Container BSONObj::getFieldNames() const {
    Container fields;
    for (auto&& elem : *this) {
        if (elem.eoo())
            break;
        fields.insert(elem.fieldName());
    }
    return fields;
}

}  // namespace mongo
