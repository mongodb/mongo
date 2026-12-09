// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/exec/document_value/document.h"

#include "mongo/base/data_type_endian.h"
#include "mongo/base/error_codes.h"
#include "mongo/bson/bson_depth.h"
#include "mongo/bson/util/builder_fwd.h"
#include "mongo/db/pipeline/field_path.h"
#include "mongo/db/query/util/validate_id.h"
#include "mongo/logv2/log.h"
#include "mongo/logv2/log_severity_suppressor.h"
#include "mongo/util/static_immortal.h"
#include "mongo/util/str.h"

#include <string_view>

#include <boost/functional/hash.hpp>
#include <boost/optional/optional.hpp>
#include <boost/smart_ptr/intrusive_ptr.hpp>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQuery

namespace mongo {
using boost::intrusive_ptr;
using std::string;
using std::vector;

namespace {

template <const auto& Fields>
bool isAnyOf(std::string_view s) {
    return [&]<size_t... Is>(std::index_sequence<Is...>) {
        return (... || (s == Fields[Is]));
    }(std::make_index_sequence<Fields.size()>{});
}

/**
 * Assert that a given field path does not exceed the length limit.
 */
void assertFieldPathLengthOK(const FieldPath& path) {
    uassert(5984700,
            "Field path exceeds path length limit",
            path.getPathLength() < BSONDepth::getMaxAllowableDepth());
}
void assertFieldPathLengthOK(const std::vector<Position>& path) {
    uassert(5984701,
            "Field path exceeds path length limit",
            path.size() < BSONDepth::getMaxAllowableDepth());
}

/**
 * Returns the BSONElement for path 'fp' and current nesting level.
 *
 * Returns EOO if the path does not exist or boost::none if an array is encountered along the path
 * (but not at the end of the path).
 */
boost::optional<BSONElement> getNestedFieldHelperBSON(BSONElement elt,
                                                      const FieldPath& fp,
                                                      size_t level) {
    if (level == fp.getPathLength()) {
        return elt;
    }

    if (elt.type() == BSONType::array) {
        return boost::none;
    } else if (elt.type() == BSONType::object) {
        auto subFieldElt = elt.embeddedObject()[fp.getFieldName(level)];
        return getNestedFieldHelperBSON(subFieldElt, fp, level + 1);
    }

    // The path continues "past" a scalar, and therefore does not exist.
    return BSONElement();
}
}  // namespace

const DocumentStorage DocumentStorage::kEmptyDoc{ConstructorTag::InitApproximateSize};


bool Document::isMetadataFieldName_cold(std::string_view s) {
    return isAnyOf<kAllMetadataFields>(s);
}

DocumentStorageIterator::DocumentStorageIterator(DocumentStorage* storage, BSONObjIterator bsonIt)
    : _bsonIt(std::move(bsonIt)),
      _bsonCurrent(_bsonIt.more() ? _bsonIt.next() : BSONElement{}),
      _first(storage->begin()),
      _it(_first),
      _end(storage->end()),
      _storage(storage) {
    while (shouldSkipDeleted()) {
        advanceOne();
    }
}

const ValueElement& DocumentStorageIterator::constructInCache() {
    // First construct the ValueElement in the document storage.
    auto pos = _storage->constructInCache(_bsonCurrent);

    // The storage may have reallocated memory so update out pointers.
    _first = _storage->begin();
    _end = _storage->end();
    _it = _first->plusBytes(pos.index);

    return *_it;
}

bool DocumentStorageIterator::shouldSkipDeleted() {
    if (!_bsonCurrent.eoo()) {
        const auto fieldName = _bsonCurrent.fieldNameStringData();

        // If we strip the metadata see if a field name matches the known list. All metadata fields
        // start with '$' so optimize for a quick bailout.
        if (_storage->bsonHasMetadata() && Document::isMetadataFieldName(fieldName)) {
            return true;
        }

        // '_first == _end' means the cache holds no fields at all (both are null when nothing has
        // been allocated yet). There is then no point in hashing the field name just to look it up
        // and miss. Note that this has to be re-checked for every field rather than hoisted out of
        // the iteration, because 'get()' can populate the cache part-way through.
        if (_first == _end) {
            // See the comment in the 'else' branch below for why this is set to nullptr.
            _it = nullptr;
            return false;
        }

        // Check if the field is in the cache and if so then check if it has been deleted (i.e. the
        // val.missing() is true).
        if (auto pos = _storage->findFieldInCache(fieldName); pos.found()) {
            _it = _first->plusBytes(pos.index);
            if (_it->kind == ValueElement::Kind::kMaybeInserted) {
                // We have found the value in the BSON so it was not in fact inserted.
                const_cast<ValueElement*>(_it)->kind = ValueElement::Kind::kCached;
            }
            if (_it->val.missing()) {
                return true;
            }
        } else {
            // This is subtle. The field is coming from the underlying BSON but it is not in the
            // cache. We set the _it pointer to nullptr here so if anybody asks for its value (by
            // dereferencing the iterator) the get() method will call constructInCache().
            // We don't want to construct the object here as in many cases caller simply loop over
            // the iterator without dereferencing.
            _it = nullptr;
        }
    } else if (!atEnd()) {
        if (_it->val.missing() || _it->kind == ValueElement::Kind::kCached) {
            return true;
        }
    }

    return false;
}

template <typename T>
Position DocumentStorage::findFieldInCache(T requested) const {
    int reqSize = requested.size();  // get size calculation out of the way if needed

    if (_numFields >= HASH_TAB_MIN) {  // hash lookup
        const unsigned hash = hashKey(requested);
        const unsigned bucket = hash & _hashTabMask;

        Position pos = _hashTab[bucket];
        while (pos.found()) {
            const ValueElement& elem = getField(pos);
            if (elem.nameLen == reqSize && memcmp(requested.data(), elem._name, reqSize) == 0) {
                return pos;
            }

            // possible collision
            pos = elem.nextCollision;
        }
    } else {  // linear scan
        for (auto it = iteratorCacheOnly(); !it.atEnd(); it.advance()) {
            if (it->nameLen == reqSize && memcmp(requested.data(), it->_name, reqSize) == 0) {
                return it.position();
            }
        }
    }

    // if we got here, there's no such field
    return Position();
}
template Position DocumentStorage::findFieldInCache<std::string_view>(std::string_view field) const;
template Position DocumentStorage::findFieldInCache<HashedFieldName>(HashedFieldName field) const;

template <typename T>
Position DocumentStorage::findField(T field) const {
    // Hide metadata-named fields so they are only accessible through the metadata API.
    if (MONGO_unlikely(_bsonHasMetadata && Document::isMetadataFieldName(field))) {
        return Position();
    }

    if (auto pos = findFieldInCache(field); pos.found()) {
        return pos;
    }

    for (auto&& bsonElement : _bson) {
        if (field == bsonElement.fieldNameStringData()) {
            return const_cast<DocumentStorage*>(this)->constructInCache(bsonElement);
        }
    }

    // if we got here, there's no such field
    return Position();
}
template Position DocumentStorage::findField<std::string_view>(std::string_view field) const;
template Position DocumentStorage::findField<HashedFieldName>(HashedFieldName field) const;

Position DocumentStorage::constructInCache(const BSONElement& elem) {
    auto savedModified = _modified;
    auto pos = getNextPosition();
    const auto fieldName = elem.fieldNameStringData();
    // This is the only place in the code that we bring a field from the backing BSON into the
    // cache. From this point out, we will not use the backing BSON for this element. Hence,
    // we account for using these many bytes of the backing BSON to be handled in the cache.
    _numBytesFromBSONInCache += elem.size();
    appendField(fieldName, ValueElement::Kind::kCached) = Value(elem);
    _modified = savedModified;

    return pos;
}

template <typename T>
Value& DocumentStorage::appendField(T field, ValueElement::Kind kind) {
    Position pos = getNextPosition();
    const int nameSize = field.size();

    // these are the same for everyone
    const Position nextCollision;
    const Value value;

    // Make room for new field (and padding at end for alignment)
    const unsigned newUsed = ValueElement::align(_usedBytes + sizeof(ValueElement) + nameSize);
    if (newUsed > _cacheEnd - _cache)
        alloc(newUsed);
    _usedBytes = newUsed;

    // Append structure of a ValueElement
    char* dest = _cache + pos.index;  // must be after alloc since it changes _cache
#define append(x)                  \
    memcpy(dest, &(x), sizeof(x)); \
    dest += sizeof(x)
    append(value);
    append(nextCollision);
    append(nameSize);
    append(kind);
    dest += field.copy(dest, field.size());
    *dest++ = '\0';  // Like std::string, there is both an explicit size and final NUL byte.
// Padding for alignment handled above
#undef append

    // Make sure next field starts where we expect it
    fassert(16486, getField(pos).next()->ptr() == _cache + _usedBytes);

    _numFields++;

    if (_numFields > HASH_TAB_MIN) {
        addFieldToHashTable(field, pos);
    } else if (_numFields == HASH_TAB_MIN) {
        // adds all fields to hash table (including the one we just added)
        rehash();
    }

    return getField(pos).val;
}
template Value& DocumentStorage::appendField<std::string_view>(std::string_view,
                                                               ValueElement::Kind);
template Value& DocumentStorage::appendField<HashedFieldName>(HashedFieldName, ValueElement::Kind);

// Call after adding field to _fields and increasing _numFields
template <AnyFieldNameTypeButStdString T>
void DocumentStorage::addFieldToHashTable(T field, Position pos) {
    ValueElement& elem = getField(pos);
    elem.nextCollision = Position();

    const unsigned bucket = bucketForKey(field);

    Position* posPtr = &_hashTab[bucket];
    while (posPtr->found()) {
        // collision: walk links and add new to end
        posPtr = &getField(*posPtr).nextCollision;
    }
    *posPtr = Position(pos.index);
}

void DocumentStorage::alloc(unsigned newSize) {
    const auto oldCapacity = allocatedBytes();
    const bool firstAlloc = !_cache;
    const bool doingRehash = needRehash();
    const size_t oldSize = _cacheEnd - _cache;

    // make new bucket count big enough
    while (needRehash() || hashTabBuckets() < HASH_TAB_INIT_SIZE)
        _hashTabMask = hashTabBuckets() * 2 - 1;

    // only allocate power-of-two sized space > 128 bytes
    size_t capacity = 128;
    while (capacity < newSize + hashTabBytes())
        capacity *= 2;

    uassert(16490, "Tried to make oversized document", capacity <= size_t(BufferMaxSize));

    auto oldCache = _cache;
    ScopeGuard deleteOldCache([oldCache, oldCapacity] {
        if (oldCache) {
            ::operator delete(oldCache, oldCapacity);
        }
    });
    _cache = static_cast<char*>(::operator new(capacity));
    _cacheEnd = _cache + capacity - hashTabBytes();

    if (!firstAlloc) {
        // This just copies the elements
        memcpy(_cache, oldCache, _usedBytes);

        if (_numFields >= HASH_TAB_MIN) {
            // if we were hashing, deal with the hash table
            if (doingRehash) {
                rehash();
            } else {
                // no rehash needed so just slide table down to new position
                memcpy(_hashTab, oldCache + oldSize, hashTabBytes());
            }
        }
    }
}

void DocumentStorage::reserveFields(size_t expectedFields) {
    fassert(16487, !_cache);

    unsigned buckets = HASH_TAB_INIT_SIZE;
    while (buckets < expectedFields)
        buckets *= 2;
    _hashTabMask = buckets - 1;

    // Using expectedFields+1 to allow space for long field names
    const size_t newSize = (expectedFields + 1) * ValueElement::align(sizeof(ValueElement));

    uassert(16491, "Tried to make oversized document", newSize <= size_t(BufferMaxSize));

    _cache = static_cast<char*>(::operator new(newSize + hashTabBytes()));
    _cacheEnd = _cache + newSize;
}

intrusive_ptr<DocumentStorage> DocumentStorage::clone() const {
    auto out = make_intrusive<DocumentStorage>(
        _bson, _bsonHasMetadata, _modified, _numBytesFromBSONInCache);

    if (_cache) {
        // Make a copy of the buffer with the fields.
        // It is very important that the positions of each field are the same after cloning.
        const size_t bufferBytes = allocatedBytes();
        out->_cache = static_cast<char*>(::operator new(bufferBytes));
        out->_cacheEnd = out->_cache + (_cacheEnd - _cache);
        memcpy(out->_cache, _cache, bufferBytes);

        out->_hashTabMask = _hashTabMask;
        out->_usedBytes = _usedBytes;
        out->_numFields = _numFields;

        dassert(out->allocatedBytes() == bufferBytes);

        // Tell values that they have been memcpyed (updates ref counts)
        for (auto it = out->iteratorCacheOnly(); !it.atEnd(); it.advance()) {
            it->val.memcpyed();
        }
    } else {
        // If we don't have a buffer, these fields should still be in their initial state.
        dassert(out->_hashTabMask == _hashTabMask);
        dassert(out->_usedBytes == _usedBytes);
        dassert(out->_numFields == _numFields);
    }

    out->_haveLazyLoadedMetadata = _haveLazyLoadedMetadata;
    out->_metadataFields = _metadataFields;
    out->_snapshottedSize = _snapshottedSize;

    return out;
}

size_t DocumentStorage::computeSize() const {
    size_t count = 0;

    // When the storage is unmodified, every cache entry is a 'kCached' mirror of a field that is
    // still present in '_bson': nothing has been inserted and nothing has been logically removed.
    // (Fields are only ever inserted through 'appendField()', which marks the storage modified via
    // the non-const 'getField(Position)' overload it returns through. 'constructInCache()' is the
    // sole caller that deliberately saves and restores the flag around that.) The field count is
    // therefore just the number of non-metadata fields in the backing BSON, which we can count
    // without consulting the cache at all.
    if (!_modified) {
        for (auto&& elem : _bson) {
            if (_bsonHasMetadata && Document::isMetadataFieldName(elem.fieldNameStringData())) {
                continue;
            }
            ++count;
        }
    } else {
        // can't use _numFields because it includes removed fields.
        for (DocumentStorageIterator it = iterator(); !it.atEnd(); it.advance())
            count++;
    }
    return count;
}

size_t DocumentStorage::getMetadataApproximateSize() const {
    return _metadataFields.getApproximateSize();
}

DocumentStorage::~DocumentStorage() {
    for (auto it = iteratorCacheOnly(); !it.atEnd(); it.advance()) {
        it->val.~Value();  // explicit destructor call
    }
    if (_cache) {
        ::operator delete(_cache, allocatedBytes());
    }
}

void DocumentStorage::reset(const BSONObj& bson, bool bsonHasMetadata) {
    _bson = bson;
    _numBytesFromBSONInCache = 0;
    _bsonHasMetadata = bsonHasMetadata;
    _modified = false;
    _snapshottedSize = 0;

    // Clean cache.
    for (auto it = iteratorCacheOnly(); !it.atEnd(); it.advance()) {
        it->val.~Value();  // explicit destructor call
    }

    if (_cache) {
        ::operator delete(_cache, allocatedBytes());
    }
    _cacheEnd = _cache = nullptr;
    _usedBytes = 0;
    _numFields = 0;
    _hashTabMask = 0;

    // Clean metadata.
    _metadataFields = DocumentMetadataFields{};
    _metadataFields.setModified(false);
}

Document DocumentStorage::shred() const {
    MutableDocument md;
    // Iterate raw bson if possible. This avoids caching all of the values in a doc that might get
    // thrown away.
    if (!isModified() && !bsonHasMetadata()) {
        for (const auto& elem : _bson) {
            md[elem.fieldNameStringData()] = Value(elem).shred();
        }
    } else {
        for (DocumentStorageIterator it = iterator(); !it.atEnd(); it.advance()) {
            const auto& valueElem = it.get();
            md[it.fieldName()] = valueElem.val.shred();
        }
    }
    md.setMetadata(DocumentMetadataFields(metadata()));
    return md.freeze();
}

void DocumentStorage::loadIntoCache() const {
    for (DocumentStorageIterator it = iterator(); !it.atEnd(); it.advance()) {
        it.get();
    }
}

void DocumentStorage::loadLazyMetadata() const {
    if (_haveLazyLoadedMetadata) {
        return;
    }

    // Skip metadata loading for BSON that does not contain system-injected metadata.
    if (!_bsonHasMetadata) {
        _haveLazyLoadedMetadata = true;
        return;
    }

    bool oldModified = _metadataFields.isModified();

    BSONObjIterator it(_bson);
    while (it.more()) {
        BSONElement elem(it.next());
        auto fieldName = elem.fieldNameStringData();
        if (fieldName.starts_with('$')) {
            if (fieldName == Document::metaFieldTextScore) {
                _metadataFields.setTextScore(elem.Double());
            } else if (fieldName == Document::metaFieldSearchScore) {
                _metadataFields.setSearchScore(elem.Double());
            } else if (fieldName == Document::metaFieldSearchHighlights) {
                _metadataFields.setSearchHighlights(Value(elem));
            } else if (fieldName == Document::metaFieldRandVal) {
                _metadataFields.setRandVal(elem.Double());
            } else if (fieldName == Document::metaFieldSortKey) {
                uassert(11503701,
                        str::stream() << "$sortKey must be an object or array type.Provided type: "
                                      << elem.type(),
                        elem.isABSONObj());
                auto bsonSortKey = elem.Obj();
                // If the sort key has exactly one field, we say it is a "single element key."
                BSONObjIterator sortKeyIt(bsonSortKey);
                uassert(31282, "Empty sort key in metadata", sortKeyIt.more());
                bool isSingleElementKey = !(++sortKeyIt).more();
                _metadataFields.setSortKey(
                    DocumentMetadataFields::deserializeSortKey(isSingleElementKey, bsonSortKey),
                    isSingleElementKey);
            } else if (fieldName == Document::metaFieldGeoNearDistance) {
                _metadataFields.setGeoNearDistance(elem.Double());
            } else if (fieldName == Document::metaFieldGeoNearPoint) {
                Value val;
                if (elem.type() == BSONType::array) {
                    val = Value(BSONArray(elem.embeddedObject()));
                } else {
                    tassert(
                        11103300, "Expected elem to be an object", elem.type() == BSONType::object);
                    val = Value(elem.embeddedObject());
                }

                _metadataFields.setGeoNearPoint(val);
            } else if (fieldName == Document::metaFieldIndexKey) {
                _metadataFields.setIndexKey(elem.Obj());
            } else if (fieldName == Document::metaFieldSearchScoreDetails) {
                _metadataFields.setSearchScoreDetails(elem.Obj());
            } else if (fieldName == Document::metaFieldSearchRootDocumentId) {
                auto status = validIdField(elem);
                uassertStatusOK(status);
                _metadataFields.setSearchRootDocumentId(Value(elem));
            } else if (fieldName == Document::metaFieldSearchSortValues) {
                _metadataFields.setSearchSortValues(elem.Obj());
            } else if (fieldName == Document::metaFieldVectorSearchScore) {
                _metadataFields.setVectorSearchScore(elem.Double());
            } else if (fieldName == Document::metaFieldSearchSequenceToken) {
                _metadataFields.setSearchSequenceToken(Value(elem));
            } else if (fieldName == Document::metaFieldScore) {
                _metadataFields.setScore(elem.Double());
            } else if (fieldName == Document::metaFieldScoreDetails) {
                _metadataFields.setScoreDetails(Value(elem));
            } else if (fieldName == Document::metaFieldStream) {
                _metadataFields.setStream(Value(elem));
            } else if (fieldName == Document::metaFieldTimeseriesBucketMinTime) {
                _metadataFields.setTimeseriesBucketMinTime(elem.Date());
            } else if (fieldName == Document::metaFieldTimeseriesBucketMaxTime) {
                _metadataFields.setTimeseriesBucketMaxTime(elem.Date());
            } else if (fieldName == Document::metaFieldChangeStreamControlEvent) {
                if (elem.type() == BSONType::string) {
                    // New wire format: the field carries the category as a string.
                    _metadataFields.setChangeStreamControlEvent(
                        DocumentMetadataFields::parseChangeStreamControlEventType(
                            elem.valueStringData()));
                } else {
                    // Legacy wire format: a boolean flag field without a category. Every control
                    // event an older binary can produce is a topology event, so default to
                    // 'topology'. The value itself has never been read.
                    _metadataFields.setChangeStreamControlEvent(
                        DocumentMetadataFields::ChangeStreamControlEventType::kTopology);
                }
            } else if (fieldName == Document::metaFieldChangeStreamResumeGapTimestamp) {
                uassert(13924601,
                        str::stream() << "$changeStreamResumeGapTimestamp must be a timestamp, "
                                         "found "
                                      << typeName(elem.type()),
                        elem.type() == BSONType::timestamp);
                _metadataFields.setChangeStreamResumeGapTimestamp(elem.timestamp());
            }
        }
    }

    _metadataFields.setModified(oldModified);
    _haveLazyLoadedMetadata = true;
}

Document::Document(const BSONObj& bson) {
    MutableDocument md;
    md.reset(bson, false);

    *this = md.freeze();
}

Document::Document(
    std::initializer_list<std::pair<std::string_view, ImplicitValue>> initializerList) {
    MutableDocument mutableDoc(initializerList.size());

    for (auto&& pair : initializerList) {
        mutableDoc.addField(pair.first, pair.second);
    }

    *this = mutableDoc.freeze();
}

Document::Document(const std::vector<std::pair<std::string_view, Value>>& fields) {
    MutableDocument mutableDoc(fields.size());
    for (auto&& pair : fields)
        mutableDoc.addField(pair.first, pair.second);
    *this = mutableDoc.freeze();
}

void Document::toBson(BSONObjBuilder* builder, size_t recursionLevel) const {
    uassert(ErrorCodes::Overflow,
            str::stream() << "cannot convert document to BSON because it exceeds the limit of "
                          << BSONDepth::getMaxAllowableDepth() << " levels of nesting",
            recursionLevel <= BSONDepth::getMaxAllowableDepth());

    if (isTriviallyConvertible()) {
        builder->appendElements(storage().bsonObj());
        return;
    }

    for (DocumentStorageIterator it = storage().iterator(); !it.atEnd(); it.advance()) {
        if (auto cached = it.cachedValue()) {
            cached->val.addToBsonObj(builder, cached->nameSD(), recursionLevel);
        } else {
            builder->append(it.currentBSONElement());
        }
    }
}

boost::optional<BSONObj> Document::toBsonIfTriviallyConvertible() const {
    if (isTriviallyConvertible()) {
        return storage().bsonObj();
    }
    return boost::none;
}

constexpr std::string_view Document::metaFieldTextScore;
constexpr std::string_view Document::metaFieldRandVal;
constexpr std::string_view Document::metaFieldSortKey;
constexpr std::string_view Document::metaFieldGeoNearDistance;
constexpr std::string_view Document::metaFieldGeoNearPoint;
constexpr std::string_view Document::metaFieldSearchScore;
constexpr std::string_view Document::metaFieldSearchHighlights;
constexpr std::string_view Document::metaFieldSearchScoreDetails;
constexpr std::string_view Document::metaFieldSearchRootDocumentId;
constexpr std::string_view Document::metaFieldSearchSortValues;
constexpr std::string_view Document::metaFieldVectorSearchScore;
constexpr std::string_view Document::metaFieldScore;
constexpr std::string_view Document::metaFieldStream;
constexpr std::string_view Document::metaFieldChangeStreamControlEvent;

void Document::toBsonStrippingMetadata(BSONObjBuilder* builder) const {
    // Only strips metadata-named fields at the top level, not in nested sub-objects.
    constexpr size_t recursionLevel = 1;
    auto warnStripped = [](std::string_view fieldName) {
        static StaticImmortal<logv2::SeveritySuppressor> logSeverity{
            Seconds{1}, logv2::LogSeverity::Warning(), logv2::LogSeverity::Debug(2)};
        LOGV2_DEBUG(12363300,
                    (*logSeverity)().toInt(),
                    "Stripping user-defined field that collides with a reserved metadata "
                    "name during cross-shard merge serialization; see "
                    "https://www.mongodb.com/docs/manual/core/dot-dollar-considerations/ "
                    "for restricted top-level field names",
                    "fieldName"_attr = redact(fieldName));
    };
    for (DocumentStorageIterator it = storage().iterator(); !it.atEnd(); it.advance()) {
        if (auto cached = it.cachedValue()) {
            if (MONGO_unlikely(isMetadataFieldName(cached->nameSD()))) {
                warnStripped(cached->nameSD());
                continue;
            }
            cached->val.addToBsonObj(builder, cached->nameSD(), recursionLevel);
        } else {
            auto element = it.currentBSONElement();
            auto fieldName = element.fieldNameStringData();
            if (MONGO_unlikely(isMetadataFieldName(fieldName))) {
                warnStripped(fieldName);
                continue;
            }
            builder->append(element);
        }
    }
}

void Document::toBsonWithMetaData(BSONObjBuilder* builder) const {
    toBsonStrippingMetadata(builder);
    toBsonWithMetaDataOnly(builder);
}

void Document::toBsonWithMetaDataOnly(BSONObjBuilder* builder) const {
    if (!metadata()) {
        return;
    }

    if (metadata().hasTextScore())
        builder->append(metaFieldTextScore, metadata().getTextScore());
    if (metadata().hasRandVal())
        builder->append(metaFieldRandVal, metadata().getRandVal());
    if (metadata().hasSortKey())
        builder->append(metaFieldSortKey,
                        DocumentMetadataFields::serializeSortKey(metadata().isSingleElementKey(),
                                                                 metadata().getSortKey()));
    if (metadata().hasGeoNearDistance())
        builder->append(metaFieldGeoNearDistance, metadata().getGeoNearDistance());
    if (metadata().hasGeoNearPoint())
        metadata().getGeoNearPoint().addToBsonObj(builder, metaFieldGeoNearPoint);
    if (metadata().hasSearchScore())
        builder->append(metaFieldSearchScore, metadata().getSearchScore());
    if (metadata().hasSearchHighlights())
        metadata().getSearchHighlights().addToBsonObj(builder, metaFieldSearchHighlights);
    if (metadata().hasIndexKey())
        builder->append(metaFieldIndexKey, metadata().getIndexKey());
    if (metadata().hasSearchScoreDetails())
        builder->append(metaFieldSearchScoreDetails, metadata().getSearchScoreDetails());
    if (metadata().hasSearchRootDocumentId())
        metadata().getSearchRootDocumentId().addToBsonObj(builder, metaFieldSearchRootDocumentId);
    if (metadata().hasSearchSortValues()) {
        builder->append(metaFieldSearchSortValues, metadata().getSearchSortValues());
    }
    if (metadata().hasSearchSequenceToken()) {
        metadata().getSearchSequenceToken().addToBsonObj(builder, metaFieldSearchSequenceToken);
    }
    if (metadata().hasVectorSearchScore()) {
        builder->append(metaFieldVectorSearchScore, metadata().getVectorSearchScore());
    }
    if (metadata().hasScore()) {
        builder->append(metaFieldScore, metadata().getScore());
    }
    if (metadata().hasStream()) {
        metadata().getStream().addToBsonObj(builder, metaFieldStream);
    }
    if (metadata().hasTimeseriesBucketMinTime()) {
        builder->append(metaFieldTimeseriesBucketMinTime, metadata().getTimeseriesBucketMinTime());
    }
    if (metadata().hasTimeseriesBucketMaxTime()) {
        builder->append(metaFieldTimeseriesBucketMaxTime, metadata().getTimeseriesBucketMaxTime());
    }
    if (metadata().isChangeStreamControlEvent()) {
        builder->append(metaFieldChangeStreamControlEvent,
                        DocumentMetadataFields::serializeChangeStreamControlEventType(
                            metadata().getChangeStreamControlEventType()));
    }
    if (metadata().hasChangeStreamResumeGapTimestamp()) {
        builder->appendTimestamp(metaFieldChangeStreamResumeGapTimestamp,
                                 metadata().getChangeStreamResumeGapTimestamp().asULL());
    }
}

Document Document::createDocumentWithMetadata(const BSONObj& documentBSON,
                                              const BSONObj& metadataBSON) {
    MutableDocument document(Document{documentBSON});
    MutableDocument metadataDocument;
    metadataDocument.reset(metadataBSON, true);
    document.setMetadata(metadataDocument.releaseMetadata());
    return document.freeze();
}

Document Document::fromBsonWithMetaData(const BSONObj& bson) {
    MutableDocument md;
    md.reset(bson, true);

    return md.freeze();
}

Document Document::getOwned() const& {
    if (isOwned()) {
        return *this;
    } else {
        MutableDocument md(*this);
        md.makeOwned();
        return md.freeze();
    }
}

Document Document::getOwned() && {
    if (isOwned()) {
        return std::move(*this);
    } else {
        MutableDocument md(std::move(*this));
        md.makeOwned();
        return md.freeze();
    }
}

MutableDocument::MutableDocument(size_t expectedFields)
    : _storageHolder(nullptr), _storage(_storageHolder) {
    if (expectedFields) {
        storage().reserveFields(expectedFields);
    }
}

MutableValue MutableDocument::getNestedFieldHelper(const FieldPath& dottedField, size_t level) {
    if (level == dottedField.getPathLength() - 1) {
        return getField(dottedField.getFieldName(level));
    } else {
        MutableDocument nested(getFieldNonLeaf(dottedField.getFieldName(level)));
        return nested.getNestedFieldHelper(dottedField, level + 1);
    }
}

MutableValue MutableDocument::getNestedField(const FieldPath& dottedField) {
    fassert(16601, dottedField.getPathLength());
    assertFieldPathLengthOK(dottedField);
    return getNestedFieldHelper(dottedField, 0);
}

MutableValue MutableDocument::getNestedFieldHelper(const vector<Position>& positions,
                                                   size_t level) {
    if (level == positions.size() - 1) {
        return getField(positions[level]);
    } else {
        MutableDocument nested(getField(positions[level]));
        return nested.getNestedFieldHelper(positions, level + 1);
    }
}

MutableValue MutableDocument::getNestedField(const vector<Position>& positions) {
    fassert(16488, !positions.empty());
    assertFieldPathLengthOK(positions);
    return getNestedFieldHelper(positions, 0);
}


boost::optional<Value> Document::getNestedScalarFieldNonCachingHelper(const FieldPath& dottedField,
                                                                      size_t level) const {
    if (!_storage) {
        return Value();
    }

    std::string_view fieldName = dottedField.getFieldName(level);

    // In many cases, the cache is empty and we can skip straight to reading from the backing BSON.
    if (isModified()) {
        if (auto val = _storage->getFieldCacheOnly(fieldName); val) {
            // Whether landing on an array (level + 1 == dottedField.getPathLength) or traversing an
            // array, return boost::none.
            if (val->getType() == BSONType::array)
                return boost::none;

            if (level + 1 == dottedField.getPathLength()) {
                return val;
            }

            if (val->getType() == BSONType::object) {
                return val->getDocument().getNestedScalarFieldNonCachingHelper(dottedField,
                                                                               level + 1);
            }

            // Returns missing when reading the sub-field of a scalar.
            return Value();
        }
    }

    // Either the value does not exist in the cache or the cache is empty so the above block is
    // skipped, now check the backing BSON.
    if (auto bsonElt = _storage->getFieldBsonOnly(fieldName); !bsonElt.eoo()) {
        auto maybeBsonElt = getNestedFieldHelperBSON(bsonElt, dottedField, level + 1);
        // Take care to avoid needlessly constructing a Value. There are 4 possible states for
        // 'maybeBsonElt':
        // 1. Scalar BSONElement --> coerce to Value and return it.
        // 2. Array BSONElement --> return boost::none per this function's contract.
        // 3. BSONElement::eoo --> path does not exist, so return an empty Value via
        // Value(BSONElement::eoo).
        // 4. boost::none --> encountered an array along the path, return boost::none.
        if (maybeBsonElt && maybeBsonElt->type() != BSONType::array)
            return Value(*maybeBsonElt);
        return boost::none;
    }

    // Path does not exist.
    return Value();
}

boost::optional<Value> Document::getNestedScalarFieldNonCaching(
    const FieldPath& dottedField) const {
    return getNestedScalarFieldNonCachingHelper(dottedField, 0);
}

static Value getNestedFieldHelper(const Document& doc,
                                  const FieldPath& fieldNames,
                                  vector<Position>* positions,
                                  size_t level) {
    const auto fieldName = fieldNames.getFieldName(level);
    const Position pos = doc.positionOf(fieldName);

    if (!pos.found())
        return Value();

    if (positions)
        positions->push_back(pos);

    if (level == fieldNames.getPathLength() - 1)
        return doc.getField(pos);

    Value val = doc.getField(pos);
    if (val.getType() != BSONType::object)
        return Value();

    return getNestedFieldHelper(val.getDocument(), fieldNames, positions, level + 1);
}

Value Document::getNestedField(const FieldPath& path, vector<Position>* positions) const {
    fassert(16489, path.getPathLength());
    assertFieldPathLengthOK(path);
    return getNestedFieldHelper(*this, path, positions, 0);
}

size_t Document::getApproximateSize() const {
    return sizeof(Document) + storage().snapshottedApproximateSize();
}

size_t Document::getCurrentApproximateSize() const {
    return sizeof(Document) + storage().currentApproximateSize();
}

size_t Document::memUsageForSorter() const {
    return storage().currentApproximateSize() - storage().bsonObjSize() +
        storage().nonCachedBsonObjSize();
}

void Document::hash_combine(size_t& seed, const StringDataComparator* stringComparator) const {
    for (DocumentStorageIterator it = storage().iterator(); !it.atEnd(); it.advance()) {
        std::string_view name = it->nameSD();
        boost::hash_range(seed, name.data(), name.data() + name.size());
        it->val.hash_combine(seed, stringComparator);
    }
}

int Document::compare(const Document& rL,
                      const Document& rR,
                      const StringDataComparator* stringComparator) {
    if (&rL.storage() == &rR.storage()) {
        // If the storage is the same (shared between the documents) then the documents must be
        // equal.
        return 0;
    }
    DocumentStorageIterator lIt = rL.storage().iterator();
    DocumentStorageIterator rIt = rR.storage().iterator();

    while (true) {
        if (lIt.atEnd()) {
            if (rIt.atEnd())
                return 0;  // documents are the same length

            return -1;  // left document is shorter
        }

        if (rIt.atEnd())
            return 1;  // right document is shorter

        const ValueElement& rField = rIt.get();
        const ValueElement& lField = lIt.get();

        // For compatibility with BSONObj::woCompare() consider the canonical type of values
        // before considerting their names.
        if (lField.val.getType() != rField.val.getType()) {
            const int rCType = canonicalizeBSONType(rField.val.getType());
            const int lCType = canonicalizeBSONType(lField.val.getType());
            if (lCType != rCType)
                return lCType < rCType ? -1 : 1;
        }

        const int nameCmp = lField.nameSD().compare(rField.nameSD());
        if (nameCmp)
            return nameCmp;  // field names are unequal

        const int valueCmp = Value::compare(lField.val, rField.val, stringComparator);
        if (valueCmp)
            return valueCmp;  // fields are unequal

        rIt.advance();
        lIt.advance();
    }
}

Document Document::deepMerge(const Document& lhs, const Document& rhs) {
    MutableDocument result(lhs);
    for (auto it = rhs.fieldIterator(); it.more();) {
        auto p = it.next();
        // Merge the values recursively if they're both documents. Otherwise, the value in 'rhs'
        // prevails.
        auto val = lhs.getField(p.first);
        if (val.getType() == BSONType::object && p.second.getType() == BSONType::object) {
            result.setField(p.first,
                            Value(Document::deepMerge(val.getDocument(), p.second.getDocument())));
        } else {
            result.setField(p.first, p.second);
        }
    }
    return result.freeze();
}

string Document::toString() const {
    if (empty())
        return "{}";

    StringBuilder out;
    const char* prefix = "{";

    for (DocumentStorageIterator it = storage().iterator(); !it.atEnd(); it.advance()) {
        out << prefix << it->nameSD() << ": " << it->val.toString();
        prefix = ", ";
    }
    out << '}';

    return out.str();
}

void Document::serializeForSorter(BufBuilder& buf) const {
    const size_t numElems = computeSize();
    buf.appendNum(static_cast<int>(numElems));

    for (DocumentStorageIterator it = storage().iterator(); !it.atEnd(); it.advance()) {
        buf.appendCStr(it->nameSD());
        it->val.serializeForSorter(buf);
    }

    metadata().serializeForSorter(buf);
}

Document Document::deserializeForSorter(BufReader& buf, const SorterDeserializeSettings&) {
    const int numElems = buf.read<LittleEndian<int>>();
    MutableDocument doc(numElems);
    for (int i = 0; i < numElems; i++) {
        std::string_view name = buf.readCStr();
        doc.addField(name, Value::deserializeForSorter(buf, Value::SorterDeserializeSettings()));
    }

    DocumentMetadataFields::deserializeForSorter(buf, &doc.metadata());

    return doc.freeze();
}
}  // namespace mongo
