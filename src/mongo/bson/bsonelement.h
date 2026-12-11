// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/base/data_type_endian.h"
#include "mongo/base/data_view.h"
#include "mongo/base/error_codes.h"
#include "mongo/base/status.h"
#include "mongo/base/status_with.h"
#include "mongo/base/string_data_comparator.h"
#include "mongo/bson/bson_comparator_interface_base.h"
#include "mongo/bson/bsontypes.h"
#include "mongo/bson/oid.h"
#include "mongo/bson/timestamp.h"
#include "mongo/bson/util/builder.h"
#include "mongo/bson/util/builder_fwd.h"
#include "mongo/config.h"  // IWYU pragma: keep
#include "mongo/platform/decimal128.h"
#include "mongo/stdx/utility.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/modules.h"
#include "mongo/util/str.h"
#include "mongo/util/time_support.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>  // strlen
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <boost/optional.hpp>
#include <fmt/format.h>

[[MONGO_MOD_PUBLIC]];

namespace mongo {
namespace bson_details {
MONGO_COMPILER_NORETURN void assertedBSONOverread();

/**
 * Test-only. When enabled, `assertedBSONOverread()` throws via `uasserted` instead of
 * `tasserted`: the same error code and exception.
 */
void setUassertedBSONOverread_ForTest(bool enabled);

/**
 * Prefer this over asserts for errors within BSON hot paths.
 * It avoids inline argument-setup and code-size overhead at
 * each call site.
 */
MONGO_COMPILER_ALWAYS_INLINE inline void assertBSONOverread(bool cond) {
    if (MONGO_unlikely(!cond)) {
        assertedBSONOverread();
    }
}
}  // namespace bson_details

class BSONObj;

class BSONElement;
class BSONObjBuilder;
class Timestamp;

class ExtendedCanonicalV200Generator;
class ExtendedRelaxedV200Generator;
class LegacyStrictGenerator;

/**
    BSONElement represents an "element" in a BSONObj.  So for the object { a : 3, b : "abc" },
    'a : 3' is the first element (key+value).

    The BSONElement object points into the BSONObj's data.  Thus the BSONObj must stay in scope
    for the life of the BSONElement.

    internals:
    <type><fieldName    ><value>
    -------- size() ------------
    -fieldNameSize-
    value()
    type()

    Construction of a BSONElement should only occur when the BSONElement is structurally valid
    and guaranteed to reside within an allocated buffer.
*/
class BSONElement {
public:
    /**
     * Tag to select a constructor overload for buffers that the caller guarantees contain
     * a structurally valid BSONElement. In particular:
     *
     * 1. the field name is a null-terminated C-string within the buffer, and 'fieldNameSize'
     * is its true size, including the NUL terminator (or 0 iff the element is EOO); and
     * 2. the element's total size is consistent with the buffer's bounds.
     *
     * Violating this contract may result in undefined behavior, particularly out-of-bounds reads.
     *
     * IMPORTANT: do not use this unless (1) the calling code provides the needed
     * guarantees, AND (2) you have a good reason (e.g., performance).
     */
    struct TrustedInitTag {
        explicit constexpr TrustedInitTag() = default;
    };

    // Declared in bsonobj_comparator_interface.h.
    class ComparatorInterface;

    /**
     * Operator overloads for relops return a DeferredComparison which can subsequently be evaluated
     * by a BSONObj::ComparatorInterface.
     */
    using DeferredComparison = BSONComparatorInterfaceBase<BSONElement>::DeferredComparison;

    /**
     * Set of rules that dictate the behavior of the comparison APIs.
     */
    using ComparisonRules = BSONComparatorInterfaceBase<BSONElement>::ComparisonRules;
    using ComparisonRulesSet = BSONComparatorInterfaceBase<BSONElement>::ComparisonRulesSet;

    /**
     * Constant double representation of 2^63, the smallest value that will overflow a long long.
     *
     * It is not safe to obtain this value by casting std::numeric_limits<long long>::max() to
     * double, because the conversion loses precision, and the C++ standard leaves it up to the
     * implementation to decide whether to round up to 2^63 or round down to the next representable
     * value (2^63 - 2^10).
     */
    static const double kLongLongMaxPlusOneAsDouble;

    /**
     * Constant 'long long' representation of 2^53 (and -2^53). This is the largest (and smallest)
     * 'long long' such that all 'long long's between the two can be safely represented as a double
     * without losing precision.
     */
    static const long long kLargestSafeLongLongAsDouble;
    static const long long kSmallestSafeLongLongAsDouble;

    /**
     * Compares two BSON elements of the same canonical type.
     *
     * Returns <0 if 'l' is less than the element 'r'.
     *         >0 if 'l' is greater than the element 'r'.
     *          0 if 'l' is equal to the element 'r'.
     */
    static int compareElements(const BSONElement& l,
                               const BSONElement& r,
                               ComparisonRulesSet rules,
                               const StringDataComparator* comparator);

    /**
     * For a buffer representing a BSON element, returns the size of the value that is located
     * after the field name.
     */
    MONGO_COMPILER_ALWAYS_INLINE static int valueSizeFromBuffer(std::span<const char> buffer,
                                                                int fieldNameSize) {
        auto type = static_cast<uint8_t>(buffer.front());
        int32_t size = kFixedSizes[type];
        if (isVariableTypeByte(type)) {
            // These types use a 32-bit int to store their size
            bson_details::assertBSONOverread(fieldNameSize + 1 + sizeof(int32_t) <= buffer.size());
            int32_t embeddedSize =
                ConstDataView(buffer.data() + fieldNameSize + 1).read<LittleEndian<int32_t>>();
            // Ensure embeddedSize is at least the minimum required size for its type.
            bson_details::assertBSONOverread(embeddedSize >= kMinEmbeddedSize[type]);
            // Use unsigned arithmetic to allow overflow. Overflow may cause the size to be
            // negative, which is caught by the next check.
            size = static_cast<int32_t>(static_cast<uint32_t>(size) +
                                        static_cast<uint32_t>(embeddedSize));
            bson_details::assertBSONOverread(size >= 1);
        }
        if (MONGO_unlikely(!size)) {
            // 0 means we have a regex, minkey, maxkey, or invalid element
            return computeRegexSize(buffer.data(), buffer.size(), fieldNameSize) - fieldNameSize -
                1;
        }
        return size - 1;
    }

    /**
     * Returns the field name size from a buffer representing a span. The size of the field name
     * includes the null terminator.
     */
    MONGO_COMPILER_ALWAYS_INLINE static int fieldNameSizeFromBuffer(std::span<const char> buffer) {
        // While we should skip the type, and add 1 for the terminating null byte, just include
        // the type byte in the strnlen call. The extra byte cancels out. As an extra bonus, this
        // also handles the EOO case, where the type byte is 0.
        const size_t len = str::inlineStrnlen(buffer.data(), buffer.size());
        bson_details::assertBSONOverread(len < buffer.size());
        return static_cast<int>(len);
    }

    static BinDataType binDataType(const char* raw, size_t length) {
        // BinData: <int len> <byte subtype> <byte[len] data>
        MONGO_verify(length >= 5);
        unsigned char c = raw[4];
        return static_cast<BinDataType>(c);
    }

    constexpr BSONElement() = default;

    /**
     * Constructs a BSONElement from part of an allocated buffer.
     *
     * The passed span starts at the start of the element and extends to one past the last byte
     * of the allocated buffer the element may occupy.
     */
    explicit BSONElement(std::span<const char> buffer)
        : _data(buffer.data()), _fieldNameSize(fieldNameSizeFromBuffer(buffer)) {
        const auto valSize = valueSizeFromBuffer(buffer, _fieldNameSize);
        const auto totalSize = static_cast<int64_t>(valSize) + 1 + _fieldNameSize;
        bson_details::assertBSONOverread(totalSize <= static_cast<int64_t>(buffer.size()));
    }

    /**
     * Constructs a known length BSONElement from part of an allocated buffer.
     *
     * The passed span starts at the start of the element and extends to one past the last byte
     * of the allocated buffer the element may occupy.
     *
     * The fieldNameSize must match 'BSONElement(d).fieldNameSize()'. In particular,
     * - it includes the NUL terminator
     * - 'fieldNameSize == 0' iff *d == EOO
     */
    constexpr BSONElement(std::span<const char> buffer, int fieldNameSize, TrustedInitTag)
        : _data(buffer.data()), _fieldNameSize(fieldNameSize) {
        // TODO SERVER-104907: enable validation here once all callers have been adjusted/fixed.
        // dassert((*buffer.data() == stdx::to_underlying(BSONType::eoo)) != bool(fieldNameSize));
    }

    /**
     * These functions, which start with a capital letter, throw if the
     * element is not of the required type. Example:
     *
     * std::string foo = obj["foo"].String(); // std::exception if not a std::string type or DNE
     */
    std::string String() const {
        return std::string{checkAndGetStringData()};
    }
    std::string_view checkAndGetStringData() const {
        return chk(BSONType::string)._valueStringDataUnchecked();
    }
    Date_t Date() const {
        return chk(BSONType::date)._dateUnchecked();
    }
    double Number() const {
        uassert(13118,
                str::stream() << "expected " << fieldName()
                              << " to have a numeric type, but it is a " << type(),
                isNumber());
        return number();
    }
    Decimal128 Decimal() const {
        return chk(BSONType::numberDecimal)._numberDecimalUnchecked();
    }
    double Double() const {
        return chk(BSONType::numberDouble)._numberDoubleUnchecked();
    }
    long long Long() const {
        return chk(BSONType::numberLong)._numberLongUnchecked();
    }
    int Int() const {
        return chk(BSONType::numberInt)._numberIntUnchecked();
    }
    bool Bool() const {
        return chk(BSONType::boolean)._booleanUnchecked();
    }

    /**
     * Transform a BSON array into a vector of BSONElements.
     * If the array keys are not in sequential order or are otherwise invalid, an exception is
     * thrown.
     */
    std::vector<BSONElement> Array() const;

    mongo::OID OID() const {
        return chk(BSONType::oid)._oidUnchecked();
    }

    /**
     * @return the embedded object associated with this field.
     * Note the returned object is a reference to within the parent bson object. If that
     * object is out of scope, this pointer will no longer be valid. Call getOwned() on the
     * returned BSONObj if you need your own copy.
     * throws AssertionException if the element is not of type object.
     */
    BSONObj Obj() const;

    /**
     * populate v with the value of the element.  If type does not match, throw exception.
     * useful in templates -- see also BSONObj::Vals().
     */
    void Val(Date_t& v) const {
        v = Date();
    }
    void Val(long long& v) const {
        v = Long();
    }
    void Val(Decimal128& v) const {
        v = Decimal();
    }
    void Val(bool& v) const {
        v = Bool();
    }
    void Val(BSONObj& v) const;
    void Val(mongo::OID& v) const {
        v = OID();
    }
    void Val(int& v) const {
        v = Int();
    }
    void Val(double& v) const {
        v = Double();
    }
    void Val(std::string& v) const {
        v = String();
    }

    /**
     * Use ok() to check if a value is assigned:
     * if( myObj["foo"].ok() ) ...
     */
    bool ok() const {
        return !eoo();
    }

    /**
     * True if this element has a value (ie not EOO).
     *
     * Makes it easier to check for a field's existence and use it:
     * if (auto elem = myObj["foo"]) {
     *     // Use elem
     * }
     * else {
     *     // default behavior
     * }
     */
    explicit operator bool() const {
        return ok();
    }

    std::string toString(bool includeFieldName = true, bool full = false) const;
    void toString(StringBuilder& s,
                  bool includeFieldName = true,
                  bool full = false,
                  bool redactValues = false,
                  int depth = 0) const;

    std::string jsonString(JsonStringFormat format,
                           bool includeSeparator,
                           bool includeFieldNames = true,
                           int pretty = 0,
                           size_t writeLimit = 0,
                           BSONObj* outTruncationResult = nullptr) const;

    BSONObj jsonStringBuffer(JsonStringFormat format,
                             bool includeSeparator,
                             bool includeFieldNames,
                             int pretty,
                             fmt::memory_buffer& buffer,
                             size_t writeLimit = 0) const;

    [[MONGO_MOD_PRIVATE]] BSONObj jsonStringGenerator(
        ExtendedCanonicalV200Generator const& generator,
        bool includeSeparator,
        bool includeFieldNames,
        int pretty,
        fmt::memory_buffer& buffer,
        size_t writeLimit = 0) const;
    [[MONGO_MOD_PRIVATE]] BSONObj jsonStringGenerator(ExtendedRelaxedV200Generator const& generator,
                                                      bool includeSeparator,
                                                      bool includeFieldNames,
                                                      int pretty,
                                                      fmt::memory_buffer& buffer,
                                                      size_t writeLimit = 0) const;
    [[MONGO_MOD_PRIVATE]] BSONObj jsonStringGenerator(LegacyStrictGenerator const& generator,
                                                      bool includeSeparator,
                                                      bool includeFieldNames,
                                                      int pretty,
                                                      fmt::memory_buffer& buffer,
                                                      size_t writeLimit = 0) const;

    [[MONGO_MOD_USE_REPLACEMENT(toString())]] operator std::string() const {
        return toString();
    }

    /**
     * Returns the type of the element
     */
    BSONType type() const {
        const signed char typeByte = ConstDataView(_data).read<signed char>();
        return static_cast<BSONType>(typeByte);
    }

    /**
     * retrieve a field within this element
     * throws exception if *this is not an embedded object
     */
    BSONElement operator[](std::string_view field) const;

    /**
     * See canonicalizeBSONType in bsontypes.h
     */
    int canonicalType() const {
        return canonicalizeBSONType(type());
    }

    /**
     * Indicates if it is the end-of-object element, which is present at the end of
     * every BSON object.
     */
    bool eoo() const {
        return type() == BSONType::eoo;
    }

    /**
     * Size of the element.
     */
    int size() const {
        return valuesize() + 1 + fieldNameSize();
    }

    /**
     * Wrap this element up as a singleton object.
     */
    BSONObj wrap() const;

    /**
     * Wrap this element up as a singleton object with a new name.
     */
    BSONObj wrap(std::string_view newName) const;

    /**
     * field name of the element.  e.g., for
     * name : "Joe"
     * "name" is the fieldname
     */
    const char* fieldName() const {
        if (eoo())
            return "";  // no fieldname for it.
        return _data + 1;
    }

    /**
     * NOTE: size includes the NULL terminator.
     */
    int fieldNameSize() const {
        return _fieldNameSize;
    }

    std::string_view fieldNameStringData() const {
        // if this dassert fails, someone passed bad arguments to the TrustedInit ctor.
        // TODO SERVER-104907: delete this check once the 'dassert' in TrustedInitTag ctor is
        // enabled.
        dassert(bool(eoo()) != bool(fieldNameSize()));
        return std::string_view(fieldName(), _fieldNameSize ? _fieldNameSize - 1 : 0);
    }

    /**
     * raw data of the element's value (so be careful).
     */
    const char* value() const {
        return _data + fieldNameSize() + 1;
    }
    /**
     * size in bytes of the element's value (when applicable).
     */
    MONGO_COMPILER_ALWAYS_INLINE int valuesize() const {
        auto type = static_cast<uint8_t>(*_data);
        int32_t size = kFixedSizes[type];
        if (isVariableTypeByte(type)) {
            // These types use a 32-bit int to store their size
            size += ConstDataView(value()).read<LittleEndian<int32_t>>();
        }
        if (MONGO_unlikely(!size))  // 0 means we have a regex, minkey, maxkey, or invalid element
            return computeRegexSize(_data, boost::none, _fieldNameSize) - _fieldNameSize - 1;
        return size - 1;
    }

    bool isBoolean() const {
        return type() == BSONType::boolean;
    }

    bool booleanSafe() const {
        return isBoolean() && _booleanUnchecked();
    }

    /**
     * Convert the value to boolean, regardless of its type, in a javascript-like fashion
     * (i.e., treats zero and null and eoo as false).
     */
    bool trueValue() const;

    /**
     * True if element is of a numeric type.
     */
    bool isNumber() const;

    /**
     * True if element is a NaN double or decimal.
     */
    bool isNaN() const;

    /**
     * These getters read the element's payload assuming the caller has already validated the
     * element's BSONType. Calling them on an element of the wrong type is a programmer error and
     * will trip a tassert (ErrorCodes::BSONInternalError).
     *
     * TODO(SERVER-96057): Consider removing some of these methods entirely, using the accessor
     * variants calling `chk` instead.
     */
    bool boolean() const {
        // We special case eoo and null. Historically this function may have been abused to treat
        // such types as falsy values (which may or may not have worked correctly). We define the
        // behavior sensibly for types where a falsy result makes sense and assert for others.
        if (auto t = type(); t == BSONType::eoo || t == BSONType::null)
            return false;
        _checkTypeFixedSize(BSONType::boolean);
        return _booleanUnchecked();
    }

    /**
     * Retrieve a java style date value from the element.
     * Ensure element is of type Date before calling.
     */
    Date_t date() const {
        _checkTypeFixedSize(BSONType::date);
        return _dateUnchecked();
    }

    /**
     * Return double value for this field. MUST be NumberDouble type.
     */
    double _numberDouble() const {
        _checkTypeFixedSize(BSONType::numberDouble);
        return _numberDoubleUnchecked();
    }

    /**
     * Return int value for this field. MUST be NumberInt type.
     */
    int _numberInt() const {
        _checkTypeFixedSize(BSONType::numberInt);
        return _numberIntUnchecked();
    }

    /**
     * Return decimal128 value for this field. MUST be NumberDecimal type.
     */
    Decimal128 _numberDecimal() const {
        _checkTypeFixedSize(BSONType::numberDecimal);
        return _numberDecimalUnchecked();
    }

    /**
     * Return long long value for this field. MUST be NumberLong type.
     */
    long long _numberLong() const {
        _checkTypeFixedSize(BSONType::numberLong);
        return _numberLongUnchecked();
    }

    /**
     * Retrieve the object ID stored in the object.
     * You must ensure the element is of type oid first.
     */
    mongo::OID __oid() const {
        _checkTypeFixedSize(BSONType::oid);
        return _oidUnchecked();
    }

    /**
     * Returns a std::string_view pointing into this element's data.
     * string, symbol, code, and dbRef share the length-prefixed layout.
     * Must be called on a string, symbol, code, or dbRef type element.
     */
    std::string_view valueStringData() const {
        _checkStringLike();
        return _valueStringDataUnchecked();
    }

    /**
     * Get the embedded object this element holds.
     */
    BSONObj embeddedObject() const;

    BSONObj codeWScopeObject() const;

    /**
     * Get raw binary data. Element must be of type BinData.
     * Doesn't handle ByteArrayDeprecated (subtype 2).
     */
    const char* binData(int& len) const {
        _checkType(BSONType::binData);
        return _binDataUnchecked(len);
    }

    /**
     * Get binary data. Element must be of type BinData.
     *
     * Handles ByteArrayDeprecated (subtype 2) for legacy support. New callers should never
     * use this subtype.
     */
    const char* binDataClean(int& len) const {
        _checkType(BSONType::binData);
        return _binDataCleanUnchecked(len);
    }

    /**
     * Must be called on a binData type element.
     */
    BinDataType binDataType() const {
        _checkType(BSONType::binData);
        return _binDataTypeUnchecked();
    }

    /**
     * Must be called on a binData type element.
     */
    std::vector<uint8_t> _binDataVector() const {
        _checkType(BSONType::binData);
        return _binDataVectorUnchecked();
    }

    /**
     * Retrieve the regex std::string for a Regex element.
     * Must be called on a regex type element.
     */
    const char* regex() const {
        _checkType(BSONType::regEx);
        return _regexUnchecked();
    }

    /**
     * Retrieve the regex flags (options) for a Regex element.
     * Must be called on a regex type element.
     */
    const char* regexFlags() const {
        _checkType(BSONType::regEx);
        return _regexFlagsUnchecked();
    }

    /**
     * Must be called on timestamp type element.
     */
    Date_t timestampTime() const {
        _checkTypeFixedSize(BSONType::timestamp);
        return _timestampTimeUnchecked();
    }

    /**
     * Must be called on timestamp type element.
     */
    unsigned int timestampInc() const {
        _checkTypeFixedSize(BSONType::timestamp);
        return _timestampIncUnchecked();
    }

    /**
     * Must be called on timestamp type element.
     */
    unsigned long long timestampValue() const {
        _checkTypeFixedSize(BSONType::timestamp);
        return _timestampValueUnchecked();
    }

    /**
     * Retrieves the value of this element as a 32 bit integer. If the BSON type is non-numeric,
     * returns zero. If the element holds a double, truncates the fractional part.
     *
     * Results in undefined behavior if called on a double that is NaN, +/-infinity, or too
     * large/small to be represented as an int.  Use 'safeNumberLong()' to safely convert an
     * arbitrary BSON element to an integer without risk of UB.
     */
    int numberInt() const;

    /**
     * Like numberInt() but with well-defined behavior for doubles that
     * are NaNs, or too large/small to be represented as int.
     * NaNs -> 0
     * very large doubles -> INT_MAX
     * very small doubles -> INT_MIN
     */
    int safeNumberInt() const;

    /**
     * Retrieves the value of this element as a 64 bit integer. If the BSON type is non-numeric,
     * returns zero. If the element holds a double, truncates the fractional part.
     *
     * Results in undefined behavior if called on a double that is NaN, +/-infinity, or too
     * large/small to be repsented as a long. Use 'safeNumberLong()' to safely convert an arbitrary
     * BSON element to an integer without risk of UB.
     */
    long long numberLong() const;

    /**
     * Like numberLong() but with well-defined behavior for doubles that
     * are NaNs, or too large/small to be represented as long longs.
     * NaNs -> 0
     * very large doubles -> LLONG_MAX
     * very small doubles -> LLONG_MIN
     */
    long long safeNumberLong() const;

    /**
     * This safeNumberLongForHash() function does the same thing as safeNumberLong, but it
     * preserves edge-case behavior from older versions.
     */
    long long safeNumberLongForHash() const;

    /**
     * Convert a numeric field to long long, and uassert the conversion is exact.
     */
    long long exactNumberLong() const;

    /**
     * Parses a BSONElement of any numeric type into a non-negative long long, failing if the value
     * is any of the following:
     *
     * - NaN.
     * - Negative.
     * - A floating point number which is not integral.
     * - Too large to fit within a 64-bit signed integer.
     */
    StatusWith<long long> parseIntegerElementToNonNegativeLong() const;

    /**
     * Parses a BSONElement of any numeric type into a long long, failing if the value
     * is any of the following:
     *
     * - NaN.
     * - A floating point number which is not integral.
     * - Too large in the positive or negative direction to fit within a 64-bit signed integer.
     */
    StatusWith<long long> parseIntegerElementToLong() const;

    /**
     * Parses a BSONElement of any numeric type into a non-negative int, failing if the value
     * is any of the following:
     *
     * - NaN
     * - Negative
     * - a non-integral number
     * - too large in the positive or negative direction to fit in an int
     */
    StatusWith<int> parseIntegerElementToNonNegativeInt() const;

    /**
     * Parses a BSONElement of any numeric type into an integer, failing if the value is:
     *
     * - NaN
     * - a non-integral number
     * - too large in the positive or negative direction to fit in an int
     */
    StatusWith<int> parseIntegerElementToInt() const;

    /**
     * Retrieve decimal value for the element safely.
     */
    Decimal128 numberDecimal() const;

    /**
     * Retrieve the numeric value of the element.  If not of a numeric type, returns 0.
     * Note: casts to double, data loss may occur with large (>52 bit) NumberLong values.
     */
    double numberDouble() const;
    /**
     * Retrieve the numeric value of the element.  If not of a numeric type, returns 0.
     * Note: casts to double, data loss may occur with large (>52 bit) NumberLong values.
     */
    double number() const {
        return numberDouble();
    }

    /**
     * Like numberDouble() but with well-defined behavior for doubles that
     * are NaNs, or too large/small to be represented as doubles.
     * NaNs -> 0
     * very large decimals -> DOUBLE_MAX
     * very small decimals -> DOUBLE_MIN
     */
    double safeNumberDouble() const;

    /**
     * True if element is null.
     */
    bool isNull() const {
        return type() == BSONType::null;
    }

    /**
     * Size of a BSON String element.
     * Requires that type() == BSONType::string.
     * @return String size including its null-termination.
     */
    int valuestrsize() const {
        // Prevent buffer overreads when calling this method on elements without values.
        _checkVariableSize();
        return _valuestrsizeUnchecked();
    }

    /**
     * for objects the size *includes* the size of the size field
     */
    size_t objsize() const {
        // Prevent buffer overreads when calling this method on elements without values.
        _checkVariableSize();
        return _objsizeUnchecked();
    }

    /**
     * Get a string's value. Returns a valid empty string if
     * `type() != BSONType::string`.
     */
    std::string_view valueStringDataSafe() const {
        return type() == BSONType::string ? _valueStringDataUnchecked() : std::string_view();
    }

    /**
     * Like valueStringDataSafe, but returns std::string.
     */
    std::string str() const {
        return std::string{valueStringDataSafe()};
    }

    /**
     * Get javascript code of a CodeWScope data element.
     */
    const char* codeWScopeCode() const {
        massert(16177, "not codeWScope", type() == BSONType::codeWScope);
        return _codeWScopeCodeUnchecked();
    }

    /**
     * Get length of the code part of the CodeWScope object
     * This INCLUDES the null char at the end
     */
    int codeWScopeCodeLen() const {
        massert(16178, "not codeWScope", type() == BSONType::codeWScope);
        return _codeWScopeCodeLenUnchecked();
    }

    /**
     * Get the scope SavedContext of a CodeWScope data element.
     */
    const char* codeWScopeScopeData() const {
        return codeWScopeCode() + _codeWScopeCodeLenUnchecked();
    }

    /**
     * uasserts if not an object
     */
    BSONObj embeddedObjectUserCheck() const;

    //
    // Comparison API.
    //
    // BSONElement instances can be compared via a raw bytewise comparison or a logical comparison.
    //
    // Logical comparison can be done either using woCompare() or with operator overloads. Most
    // callers should prefer operator overloads. Note that the operator overloads return a
    // DeferredComparison, which must subsequently be evaluated by a
    // BSONElement::ComparatorInterface. See bsonelement_comparator_interface.h for details.
    //

    /**
     * Compares the raw bytes of the two BSONElements, including the field names. This will treat
     * different types (e.g. integers and doubles) as distinct values, even if they have the same
     * field name and bit pattern in the value portion of the BSON element.
     */
    bool binaryEqual(const BSONElement& rhs) const;

    /**
     * Compares the raw bytes of the two BSONElements, excluding the field names. This will treat
     * different types (e.g integers and doubles) as distinct values, even if they have the same bit
     * pattern in the value portion of the BSON element.
     */
    bool binaryEqualValues(const BSONElement& rhs) const;

    /**
     * Compares two BSON Elements using the rules specified by 'rules' and the 'comparator' for
     * string comparisons.
     *
     * Returns <0 if 'this' is less than 'elem'.
     *         >0 if 'this' is greater than 'elem'.
     *          0 if 'this' is equal to 'elem'.
     */
    int woCompare(const BSONElement& elem,
                  ComparisonRulesSet rules = ComparisonRules::kConsiderFieldName,
                  const StringDataComparator* comparator = nullptr) const;

    DeferredComparison operator<(const BSONElement& other) const {
        return DeferredComparison(DeferredComparison::Type::kLT, *this, other);
    }

    DeferredComparison operator<=(const BSONElement& other) const {
        return DeferredComparison(DeferredComparison::Type::kLTE, *this, other);
    }

    DeferredComparison operator>(const BSONElement& other) const {
        return DeferredComparison(DeferredComparison::Type::kGT, *this, other);
    }

    DeferredComparison operator>=(const BSONElement& other) const {
        return DeferredComparison(DeferredComparison::Type::kGTE, *this, other);
    }

    DeferredComparison operator==(const BSONElement& other) const {
        return DeferredComparison(DeferredComparison::Type::kEQ, *this, other);
    }

    DeferredComparison operator!=(const BSONElement& other) const {
        return DeferredComparison(DeferredComparison::Type::kNE, *this, other);
    }

    const char* rawdata() const {
        return _data;
    }

    /**
     * True if this element may contain subobjects.
     */
    bool mayEncapsulate() const {
        switch (type()) {
            case BSONType::object:
            case BSONType::array:
            case BSONType::codeWScope:
                return true;
            default:
                return false;
        }
    }

    /**
     * True if this element can be a BSONObj
     */
    bool isABSONObj() const {
        switch (type()) {
            case BSONType::object:
            case BSONType::array:
                return true;
            default:
                return false;
        }
    }

    /**
     * Returns BSON types Timestamp and Date as Timestamp.
     *
     * This can be dangerous if the result is used for comparisons as Timestamp is an unsigned type
     * where Date is signed. Instead, consider using date() when a timestamp before the unix epoch
     * is possible.
     */
    Timestamp timestamp() const {
        if (type() == BSONType::date || type() == BSONType::timestamp) {
            return Timestamp(_timestampValueUnchecked());
        }
        return Timestamp();
    }

    bool isBinData(BinDataType bdt) const {
        return (type() == BSONType::binData) && (_binDataTypeUnchecked() == bdt);
    }

    std::array<unsigned char, 16> uuid() const {
        int len = 0;
        const char* data = nullptr;
        if (isBinData(BinDataType::newUUID)) {
            data = _binDataUnchecked(len);
        }
        uassert(ErrorCodes::InvalidUUID,
                "uuid must be a 16-byte binary field with UUID (4) subtype",
                len == 16);
        std::array<unsigned char, 16> result;
        memcpy(&result, data, len);
        return result;
    }

    std::array<unsigned char, 16> md5() const {
        int len = 0;
        const char* data = nullptr;
        if (isBinData(BinDataType::MD5Type)) {
            data = _binDataUnchecked(len);
        }
        uassert(40437, "md5 must be a 16-byte binary field with MD5 (5) subtype", len == 16);
        std::array<unsigned char, 16> result;
        memcpy(&result, data, len);
        return result;
    }

    const char* dbrefNS() const {
        uassert(10063, "not a dbref", type() == BSONType::dbRef);
        return _dbrefNSUnchecked();
    }

    mongo::OID dbrefOID() const {
        uassert(10064, "not a dbref", type() == BSONType::dbRef);
        return _dbrefOIDUnchecked();
    }

    std::string _asCode() const;

    bool coerce(std::string* out) const;

    /**
     * Coerces the value to an int. If the value type is NumberDouble, the value is rounded to
     * a closest integer towards zero. If the value type is NumberDecimal, the value is rounded to a
     * closest integer, but ties are rounded to an even integer. Returns false, if the value cannot
     * be coerced.
     */
    bool coerce(int* out) const;

    /**
     * Coerces the value to a long long. If the value type is NumberDouble, the value is rounded to
     * a closest integer towards zero. If the value type is NumberDecimal, the value is rounded to a
     * closest integer, but ties are rounded to an even integer. Returns false, if the value cannot
     * be coerced.
     */
    bool coerce(long long* out) const;
    bool coerce(double* out) const;
    bool coerce(bool* out) const;
    bool coerce(Decimal128* out) const;
    bool coerce(std::vector<std::string>* out) const;

    template <typename T>
    Status tryCoerce(T* out) const;

private:
    static bool isVariableTypeByte(uint8_t t) {
        return t < 32 && (uint32_t{1} << t) & kVariableSizeMask;
    }

    // This needs to be 2 elements because we check the strlen of data + 1 and GCC sees that as
    // accessing beyond the end of a constant string, even though we always check whether the
    // element is an eoo.
    static constexpr const char kEooElement[2] = {'\0', '\0'};

    /**
     *  The kFixedSizes table provides the fixed size of each element type, including the type byte,
     *  but excluding the field name and its terminating 0 byte, and excluding the variable sized
     *  part for objects, arrays, strings, etc. Elements that are 0 may be regex/minkey/maxkey
     *  elements, or elements with invalid types. The table is extended to 256 bytes to make it more
     *  likely that we will error on such invalid type bytes in the case of memory corruption.
     *  The alignas clause ensures the first part of the table fits on a single cache line, which
     *  avoids performance changes due to memory layout.
     */
    static constexpr uint8_t kFixedSizes alignas(32)[256] = {
        1,                        // 0x00 EOO
        9,                        // 0x01 NumberDouble
        5,                        // 0x02 String
        1,                        // 0x03 Object
        1,                        // 0x04 Array
        6,                        // 0x05 BinData
        1,                        // 0x06 Undefined
        13,                       // 0x07 ObjectID
        2,                        // 0x08 Bool
        9,                        // 0x09 Date
        1,                        // 0x0a Null
        0,                        // 0x0b Regex
        17,                       // 0x0c DBRef
        5,                        // 0x0d Code
        5,                        // 0x0e Symbol
        1,                        // 0x0f CodeWScope
        5,                        // 0x10 NumberInt
        9,                        // 0x11 Timestamp
        9,                        // 0x12 NumberLong
        17,                       // 0x13 NumberDecimal
        0,  0, 0, 0,              // 0x14 - 0x17 (reserved)
        0,  0, 0, 0, 0, 0, 0, 0,  // 0x18 - 0x1f (reserved)
    };
    MONGO_STATIC_ASSERT(sizeof(kFixedSizes) == 256);

    /**
     * Minimum allowed embedded size for each variable-size type.
     */
    alignas(32) static constexpr std::array<int8_t, 32> kMinEmbeddedSize = [] {
        std::array<int8_t, 32> mins{};
        mins[stdx::to_underlying(BSONType::string)] = 1;
        mins[stdx::to_underlying(BSONType::object)] = 5;
        mins[stdx::to_underlying(BSONType::array)] = 5;
        mins[stdx::to_underlying(BSONType::binData)] = 0;
        mins[stdx::to_underlying(BSONType::dbRef)] = 1;
        mins[stdx::to_underlying(BSONType::code)] = 1;
        mins[stdx::to_underlying(BSONType::symbol)] = 1;
        mins[stdx::to_underlying(BSONType::codeWScope)] = 14;
        return mins;
    }();

    /**
     * The kVariableSizeMask table provides a mask for the types that have a variable size. The mask
     * is 1 << type, so that we can use it to check whether a type is variable size with a single
     * bit test.
     */
    static constexpr uint32_t kVariableSizeMask =  // equal to 0xf03cu (61500)
        (1u << stdx::to_underlying(BSONType::string)) |
        (1u << stdx::to_underlying(BSONType::object)) |
        (1u << stdx::to_underlying(BSONType::array)) |
        (1u << stdx::to_underlying(BSONType::binData)) |
        (1u << stdx::to_underlying(BSONType::dbRef)) | (1u << stdx::to_underlying(BSONType::code)) |
        (1u << stdx::to_underlying(BSONType::symbol)) |
        (1u << stdx::to_underlying(BSONType::codeWScope));

    /**
     * This is an out-of-line helper only for use as the slow path of valuesize()!
     *
     * Computes the size of the encoding of a Regex, MinKey or MaxKey. Throws if the element is
     * not any of these. This function is suitable as a fallback after other known BSON types are
     * handled, as it will try to dump extra diagnostic information in case of memory corruption.
     *
     * If a buffer size is given, this function will also bound check.
     */
    static int computeRegexSize(const char* elem,
                                boost::optional<int> bufferSize,
                                int fieldNameSize);

    /**
     * This is to enable structured bindings for BSONElement, it should not be used explicitly.
     * When used in a structed binding, BSONElement behaves as-if it is a
     * std::pair<std::string_view, BSONElement>.
     *
     * Example:
     *   for (auto [name, elem] : someBsonObj) {...}
     */
    template <size_t I>
    friend auto get(const BSONElement& elem) {
        static_assert(I <= 1);
        if constexpr (I == 0) {
            return elem.fieldNameStringData();
        } else if constexpr (I == 1) {
            return elem;
        }
    }

    /**
     * Get a string's value. Also gives you start of the real data for an embedded object.
     * You must assure data is of an appropriate type first, like the type check in
     * valueStringDataSafe(). You should use the string's size when performing any operations
     * on the data to disambiguate between potential embedded null's and the terminating null.
     * This function is only used in limited forms internally. Not to be exposed publicly.
     * If a char* is desired use valueStringDataSafe().data().
     */
    const char* valuestr() const {
        return value() + 4;
    }

    template <typename Generator>
    BSONObj _jsonStringGenerator(const Generator& g,
                                 bool includeSeparator,
                                 bool includeFieldNames,
                                 int pretty,
                                 fmt::memory_buffer& buffer,
                                 size_t writeLimit) const;

    friend class BSONObjIterator;
    friend class BSONObjStlIterator;
    friend class BSONObj;

    bool _booleanUnchecked() const {
        return static_cast<bool>(*value());
    }

    Date_t _dateUnchecked() const {
        return Date_t::fromMillisSinceEpoch(ConstDataView(value()).read<LittleEndian<long long>>());
    }

    double _numberDoubleUnchecked() const {
        return ConstDataView(value()).read<LittleEndian<double>>();
    }

    int _numberIntUnchecked() const {
        return ConstDataView(value()).read<LittleEndian<int>>();
    }

    Decimal128 _numberDecimalUnchecked() const {
        uint64_t low = ConstDataView(value()).read<LittleEndian<long long>>();
        uint64_t high = ConstDataView(value() + sizeof(long long)).read<LittleEndian<long long>>();
        return Decimal128(Decimal128::Value({low, high}));
    }

    long long _numberLongUnchecked() const {
        return ConstDataView(value()).read<LittleEndian<long long>>();
    }

    mongo::OID _oidUnchecked() const {
        return OID::from(value());
    }

    int _valuestrsizeUnchecked() const {
        return ConstDataView(value()).read<LittleEndian<int>>();
    }

    size_t _objsizeUnchecked() const {
        return ConstDataView(value()).read<LittleEndian<uint32_t>>();
    }

    std::string_view _valueStringDataUnchecked() const {
        return std::string_view(valuestr(), _valuestrsizeUnchecked() - 1);
    }

    BSONObj _embeddedObjectUnchecked() const;

    // CodeWScope value layout:
    //   [int32 totalSize][int32 codeLenWithNull][char[codeLenWithNull] code][BSONObj scope]
    static constexpr int kCodeWScopeHeaderSize =
        sizeof(int32_t) + sizeof(int32_t);      // totalSize + codeLenWithNull
    static constexpr int kMinScopeObjSize = 5;  // BSONObj::kMinBSONLength
    static constexpr int kMinCodeWScopeSize = kCodeWScopeHeaderSize + 1 + kMinScopeObjSize;

    void _checkCodeWScope() const {
        const int totalSize = _valuestrsizeUnchecked();
        bson_details::assertBSONOverread(totalSize >= kMinCodeWScopeSize);

        const int codeLen = ConstDataView(value() + sizeof(int32_t)).read<LittleEndian<int32_t>>();
        const int maxCodeLen = totalSize - kCodeWScopeHeaderSize - kMinScopeObjSize;
        bson_details::assertBSONOverread(codeLen > 0 && codeLen <= maxCodeLen);

        const char* code = value() + kCodeWScopeHeaderSize;
        bson_details::assertBSONOverread(code[codeLen - 1] == '\0');

        const char* scopePtr = code + codeLen;
        const int scopeSize = ConstDataView(scopePtr).read<LittleEndian<int32_t>>();
        const int maxScopeSize = totalSize - kCodeWScopeHeaderSize - codeLen;
        bson_details::assertBSONOverread(scopeSize >= kMinScopeObjSize &&
                                         scopeSize <= maxScopeSize);
    }

    const char* _codeWScopeCodeUnchecked() const {
        _checkCodeWScope();
        return value() + kCodeWScopeHeaderSize;
    }

    int _codeWScopeCodeLenUnchecked() const {
        _checkCodeWScope();
        return ConstDataView(value() + sizeof(int32_t)).read<LittleEndian<int32_t>>();
    }

    std::string_view _codeWScopeCodeStringViewUnchecked() const {
        const int codeLen = _codeWScopeCodeLenUnchecked();
        return std::string_view(value() + kCodeWScopeHeaderSize, static_cast<size_t>(codeLen - 1));
    }

    BSONObj _codeWScopeObjectUnchecked() const;

    const char* _binDataUnchecked(int& len) const {
        // BinData: <int len> <byte subtype> <byte[len] data>
        len = _valuestrsizeUnchecked();
        return value() + 5;
    }

    const char* _binDataCleanUnchecked(int& len) const {
        // BinData: <int len> <byte subtype> <byte[len] data>
        if (_binDataTypeUnchecked() != ByteArrayDeprecated) {
            return _binDataUnchecked(len);
        } else {
            // Skip extra size
            auto ssize = _valuestrsizeUnchecked();
            if (ssize >= 4) {
                len = ssize - 4;
                return value() + 5 + 4;
            } else {
                len = 0;
                return nullptr;
            }
        }
    }

    BinDataType _binDataTypeUnchecked() const {
        // BinData: <int len> <byte subtype> <byte[len] data>
        unsigned char c = (value() + 4)[0];
        return static_cast<BinDataType>(c);
    }

    std::vector<uint8_t> _binDataVectorUnchecked() const {
        auto first = reinterpret_cast<const uint8_t*>(value()) + 5;
        auto last = first + _valuestrsizeUnchecked();
        if (_binDataTypeUnchecked() == ByteArrayDeprecated)
            first += std::min<size_t>(4, last - first);  // skip extra int32 size.
        return {first, last};
    }

    const char* _regexUnchecked() const {
        return value();
    }

    const char* _regexFlagsUnchecked() const {
        const char* p = _regexUnchecked();
        return p + strlen(p) + 1;
    }

    Date_t _timestampTimeUnchecked() const {
        unsigned long long t = ConstDataView(value() + 4).read<LittleEndian<unsigned int>>();
        return Date_t::fromMillisSinceEpoch(t * 1000);
    }

    unsigned int _timestampIncUnchecked() const {
        return ConstDataView(value()).read<LittleEndian<unsigned int>>();
    }

    unsigned long long _timestampValueUnchecked() const {
        return ConstDataView(value()).read<LittleEndian<unsigned long long>>();
    }

    // DBRef value layout:
    //   [int32 nsLenWithNull][char[nsLenWithNull] ns][byte[12] oid]
    void _validateDBRef() const {
        const int nsLen = _valuestrsizeUnchecked();
        bson_details::assertBSONOverread(nsLen > 0 && valuestr()[nsLen - 1] == '\0');
    }

    const char* _dbrefNSUnchecked() const {
        _validateDBRef();
        return valuestr();
    }

    std::string_view _dbrefNSStringViewUnchecked() const {
        _validateDBRef();
        return std::string_view(valuestr(), static_cast<size_t>(_valuestrsizeUnchecked() - 1));
    }

    mongo::OID _dbrefOIDUnchecked() const {
        _validateDBRef();
        return mongo::OID::from(valuestr() + _valuestrsizeUnchecked());
    }

    /**
     * _check* functions are used on accessors that didn't check the embedded type, because it was
     * assumed that the caller checked the type already. TODO: Consider removing these functions
     * and opting for the uassert throwing `chk` for all accessors.
     */
    MONGO_COMPILER_ALWAYS_INLINE void _checkType(BSONType expected) const {
        bson_details::assertBSONOverread(type() == expected);
    }

    /**
     * A looser variant of _checkType for accessors of fixed-size types. Accepts reading the
     * payload of one fixed-size type through the accessor of a different fixed-size type (type
     * punning, e.g. a Date through the Timestamp accessors), as long as the actual type
     * guarantees at least as many value bytes as the accessor reads.
     */
    MONGO_COMPILER_ALWAYS_INLINE void _checkTypeFixedSize(BSONType expected) const {
        const auto t = static_cast<uint8_t>(type());
        const auto actualSize = kFixedSizes[t];
        const auto expectedSize = kFixedSizes[static_cast<uint8_t>(expected)];
        const auto isFixedSize = t < 32 && !((1u << t) & kVariableSizeMask);
        bson_details::assertBSONOverread(isFixedSize && actualSize >= expectedSize);
    }

    MONGO_COMPILER_ALWAYS_INLINE void _checkStringLike() const {
        const auto t = type();
        // Expect most callers of this function will be on string types.
        if (MONGO_unlikely(t != BSONType::string)) {
            bson_details::assertBSONOverread(t == BSONType::symbol || t == BSONType::code ||
                                             t == BSONType::dbRef);
        }
    }

    MONGO_COMPILER_ALWAYS_INLINE void _checkObjectLike() const {
        const auto t = type();
        bson_details::assertBSONOverread(t == BSONType::object || t == BSONType::array);
    }

    MONGO_COMPILER_ALWAYS_INLINE void _checkVariableSize() const {
        const auto t = static_cast<uint8_t>(type());
        bson_details::assertBSONOverread(t < 32 && ((1u << t) & kVariableSizeMask));
    }

    const BSONElement& chk(BSONType t) const {
        if (MONGO_unlikely(t != type())) {
            StringBuilder ss;
            if (eoo())
                ss << "field not found, expected type " << t;
            else
                ss << "wrong type for field (" << fieldName() << ") " << type() << " != " << t;
            uasserted(13111, ss.str());
        }
        return *this;
    }

    const char* _data = kEooElement;
    int _fieldNameSize = 0;  // internal size includes null terminator, 0 for EOO
};

inline bool BSONElement::trueValue() const {
    // NOTE Behavior changes must be replicated in Value::coerceToBool().
    switch (type()) {
        case BSONType::numberLong:
            return _numberLongUnchecked() != 0;
        case BSONType::numberDouble:
            return _numberDoubleUnchecked() != 0;
        case BSONType::numberDecimal:
            return _numberDecimalUnchecked().isNotEqual(Decimal128(0));
        case BSONType::numberInt:
            return _numberIntUnchecked() != 0;
        case BSONType::boolean:
            return _booleanUnchecked();
        case BSONType::eoo:
        case BSONType::null:
        case BSONType::undefined:
            return false;
        default:
            return true;
    }
}

/**
 * @return true if element is of a numeric type.
 */
inline bool BSONElement::isNumber() const {
    switch (type()) {
        case BSONType::numberLong:
        case BSONType::numberDouble:
        case BSONType::numberDecimal:
        case BSONType::numberInt:
            return true;
        default:
            return false;
    }
}

inline bool BSONElement::isNaN() const {
    switch (type()) {
        case BSONType::numberDouble: {
            double d = _numberDoubleUnchecked();
            return std::isnan(d);
        }
        case BSONType::numberDecimal: {
            Decimal128 d = _numberDecimalUnchecked();
            return d.isNaN();
        }
        default:
            return false;
    }
}

inline Decimal128 BSONElement::numberDecimal() const {
    switch (type()) {
        case BSONType::numberDouble:
            return Decimal128(_numberDoubleUnchecked());
        case BSONType::numberInt:
            return Decimal128(_numberIntUnchecked());
        case BSONType::numberLong:
            return Decimal128(static_cast<int64_t>(_numberLongUnchecked()));
        case BSONType::numberDecimal:
            return _numberDecimalUnchecked();
        default:
            return Decimal128::kNormalizedZero;
    }
}

inline double BSONElement::numberDouble() const {
    switch (type()) {
        case BSONType::numberDouble:
            return _numberDoubleUnchecked();
        case BSONType::numberInt:
            return _numberIntUnchecked();
        case BSONType::numberLong:
            return _numberLongUnchecked();
        case BSONType::numberDecimal:
            return _numberDecimalUnchecked().toDouble();
        default:
            return 0;
    }
}

inline double BSONElement::safeNumberDouble() const {
    switch (type()) {
        case BSONType::numberDouble: {
            double d = _numberDoubleUnchecked();
            if (std::isnan(d)) {
                return 0;
            }
            return d;
        }
        case BSONType::numberInt: {
            return _numberIntUnchecked();
        }
        case BSONType::numberLong: {
            long long d = _numberLongUnchecked();
            if (d > 0 && d > kLargestSafeLongLongAsDouble) {
                return static_cast<double>(kLargestSafeLongLongAsDouble);
            }
            if (d < 0 && d < kSmallestSafeLongLongAsDouble) {
                return static_cast<double>(kSmallestSafeLongLongAsDouble);
            }
            return d;
        }
        case BSONType::numberDecimal: {
            Decimal128 d = _numberDecimalUnchecked();
            if (d.isNaN()) {
                return 0;
            }
            if (d.isGreater(Decimal128(std::numeric_limits<double>::max()))) {
                return std::numeric_limits<double>::max();
            }
            if (d.isLess(Decimal128(std::numeric_limits<double>::min()))) {
                return std::numeric_limits<double>::min();
            }
            return d.toDouble();
        }
        default:
            return 0;
    }
}

inline int BSONElement::numberInt() const {
    switch (type()) {
        case BSONType::numberDouble:
            return safeNumberInt();
        case BSONType::numberInt:
            return _numberIntUnchecked();
        case BSONType::numberLong:
            return (int)_numberLongUnchecked();
        case BSONType::numberDecimal:
            return _numberDecimalUnchecked().toInt();
        default:
            return 0;
    }
}

inline int BSONElement::safeNumberInt() const {
    return static_cast<int>(std::clamp<long long>(
        safeNumberLong(), std::numeric_limits<int>::min(), std::numeric_limits<int>::max()));
}

inline long long BSONElement::numberLong() const {
    switch (type()) {
        case BSONType::numberDouble:
            return safeNumberLong();
        case BSONType::numberInt:
            return _numberIntUnchecked();
        case BSONType::numberLong:
            return _numberLongUnchecked();
        case BSONType::numberDecimal:
            return _numberDecimalUnchecked().toLong();
        default:
            return 0;
    }
}

/**
 * Like numberLong() but with well-defined behavior for doubles and decimals that
 * are NaNs, or too large/small to be represented as long longs.
 * NaNs -> 0
 * very large values -> LLONG_MAX
 * very small values -> LLONG_MIN
 */
inline long long BSONElement::safeNumberLong() const {
    switch (type()) {
        case BSONType::numberDouble: {
            double d = _numberDoubleUnchecked();
            if (std::isnan(d)) {
                return 0;
            }
            if (!(d < kLongLongMaxPlusOneAsDouble)) {
                return std::numeric_limits<long long>::max();
            }
            if (d < std::numeric_limits<long long>::min()) {
                return std::numeric_limits<long long>::min();
            }
            return static_cast<long long>(d);
        }
        case BSONType::numberDecimal: {
            Decimal128 d = _numberDecimalUnchecked();
            if (d.isNaN()) {
                return 0;
            }
            if (d.isGreater(Decimal128(std::numeric_limits<int64_t>::max()))) {
                return static_cast<long long>(std::numeric_limits<int64_t>::max());
            }
            if (d.isLess(Decimal128(std::numeric_limits<int64_t>::min()))) {
                return static_cast<long long>(std::numeric_limits<int64_t>::min());
            }
            return numberLong();
        }
        default:
            return numberLong();
    }
}

/**
 * Attempt to coerce the BSONElement to a primitive type. For integral targets, we do additional
 * checking that the source number is a finite real number and fits within the target type after
 * rounding to the closest integer towards zero. Note that for NumberDecimal types the real number
 * rounding behavior of this method is different from one employed by 'coerce'.
 */
template <typename T>
Status BSONElement::tryCoerce(T* out) const {
    if constexpr (std::is_integral<T>::value && !std::is_same<bool, T>::value) {
        long long val;
        if (type() == BSONType::numberDouble) {
            double d = _numberDoubleUnchecked();
            if (!std::isfinite(d)) {
                return {ErrorCodes::BadValue, "Unable to coerce NaN/Inf to integral type"};
            }
            constexpr bool sameMax =
                std::numeric_limits<T>::max() == std::numeric_limits<long long>::max();
            if ((!sameMax && d > static_cast<double>(std::numeric_limits<T>::max())) ||
                (sameMax && d >= static_cast<double>(std::numeric_limits<T>::max())) ||
                (d < std::numeric_limits<T>::lowest())) {
                return {ErrorCodes::BadValue, "Out of bounds coercing to integral value"};
            }
            val = static_cast<long long>(d);
        } else if (type() == BSONType::numberDecimal) {
            Decimal128 d = _numberDecimalUnchecked();
            if (!d.isFinite()) {
                return {ErrorCodes::BadValue, "Unable to coerce NaN/Inf to integral type"};
            }
            d = d.round(Decimal128::RoundingMode::kRoundTowardZero);
            if (d.isGreater(Decimal128(std::numeric_limits<T>::max())) ||
                d.isLess(Decimal128(std::numeric_limits<T>::lowest()))) {
                return {ErrorCodes::BadValue, "Out of bounds coercing to integral value"};
            }
            uint32_t signalingFlags = Decimal128::SignalingFlag::kNoFlag;
            val = d.toLongExact(&signalingFlags);
            tassert(5732103,
                    "decimal128 number exact conversion to long failed",
                    Decimal128::SignalingFlag::kNoFlag == signalingFlags);
        } else if (type() == BSONType::boolean) {
            *out = _booleanUnchecked();
            return Status::OK();
        } else if (!coerce(&val)) {
            return {ErrorCodes::BadValue, "Unable to coerce value to integral type"};
        }

        if (std::is_same<long long, T>::value) {
            *out = val;
            return Status::OK();
        }

        if ((val > std::numeric_limits<T>::max()) || (val < std::numeric_limits<T>::lowest())) {
            return {ErrorCodes::BadValue, "Out of bounds coercing to integral value"};
        }

        *out = static_cast<T>(val);
        return Status::OK();
    }

    if (!coerce(out)) {
        return {ErrorCodes::BadValue, "Unable to coerce value to correct type"};
    }

    return Status::OK();
}
/**
 * This safeNumberLongForHash() function does the same thing as safeNumberLong, but it preserves
 * edge-case behavior from older versions. It's provided for use by hash functions that need to
 * maintain compatibility with older versions. Don't make any changes to safeNumberLong() without
 * ensuring that this function (which is implemented in terms of safeNumberLong()) has exactly the
 * same behavior.
 *
 * Historically, safeNumberLong() used a check that would consider 2^63 to be safe to cast to
 * int64_t, but that cast actually overflows. On most platforms, the undefined cast of 2^63 to
 * int64_t would roll over to -2^63, and that's the behavior we preserve here explicitly.
 *
 * The new safeNumberLong() function uses a tight bound, allowing it to correctly clamp double 2^63
 * to the max 64-bit int (2^63 - 1).
 */
inline long long BSONElement::safeNumberLongForHash() const {
    // Rather than relying on the undefined overflow conversion, we maintain compatibility by
    // explicitly checking for a 2^63 double value and returning -2^63.
    if (type() == BSONType::numberDouble &&
        _numberDoubleUnchecked() == BSONElement::kLongLongMaxPlusOneAsDouble) {
        return std::numeric_limits<long long>::lowest();
    } else {
        return safeNumberLong();
    }
}

inline long long BSONElement::exactNumberLong() const {
    return uassertStatusOK(parseIntegerElementToLong());
}

}  // namespace mongo

// These template specializations in namespace std are required in order to support structured
// bindings using the "tuple protocol".
namespace std {
template <>
struct tuple_size<mongo::BSONElement> : std::integral_constant<size_t, 2> {};
template <size_t I>
struct tuple_element<I, mongo::BSONElement>
    : std::tuple_element<I, std::pair<std::string_view, mongo::BSONElement>> {};
}  // namespace std
