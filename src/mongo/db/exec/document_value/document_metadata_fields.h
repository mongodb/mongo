// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/bson/bsonobj.h"
#include "mongo/bson/oid.h"
#include "mongo/bson/timestamp.h"
#include "mongo/bson/util/builder.h"
#include "mongo/bson/util/builder_fwd.h"
#include "mongo/db/exec/document_value/value.h"
#include "mongo/db/record_id.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/bufreader.h"
#include "mongo/util/modules.h"
#include "mongo/util/time_support.h"

#include <bitset>
#include <cstddef>
#include <cstdint>
#include <iosfwd>
#include <memory>
#include <string_view>
#include <utility>

namespace [[MONGO_MOD_PUBLIC]] mongo {
/**
 * This class represents the metadata that the query execution engine can associate with a
 * particular intermediate result (either index key or document) passing between execution stages.
 *
 * Since most documents do not have metadata, this class can be left in an uninitialized state, in
 * which case no memory is allocated to hold the metadata. The operator bool() overload can be used
 * to determine whether or not a DocumentMetadataFields object is uninitialized (and thus has no
 * metadata).
 *
 * Calling any of the setters is legal on an uninitialized object, and will cause the
 * DocumentMetadataFields to transition to an initialized state.
 *
 * A DocumentMetadataFields is copy constructible, copy assignable, move constructible, and move
 * assignable.
 */
class DocumentMetadataFields {
public:
    enum MetaType : char {
        // Start from 1 so that these values can be stored in a bitset.
        kGeoNearDist = 1,
        kGeoNearPoint,
        kIndexKey,
        kRandVal,
        kRecordId,
        kSearchHighlights,
        kSearchScore,
        kSortKey,
        kTextScore,
        kSearchScoreDetails,
        kTimeseriesBucketMinTime,
        kTimeseriesBucketMaxTime,
        kSearchSortValues,
        kVectorSearchScore,
        kSearchSequenceToken,
        kScore,
        kScoreDetails,
        kStream,
        kChangeStreamControlEvent,
        kSearchRootDocumentId,
        kChangeStreamResumeGapTimestamp,

        // New fields must be added before the kNumFields sentinel.
        kNumFields
    };

    /**
     * Category of a change stream control event. Every control event that exists today is a
     * 'kTopology' event; 'kAccounting' is reserved for an upcoming end-of-transaction accounting
     * control event. The category is server-internal: it has no $meta name and cannot be set via
     * $setMetadata.
     */
    enum class ChangeStreamControlEventType : std::uint8_t {
        // Starts at 1 so that 0 is never a valid category (e.g. in a zeroed sorter buffer). The
        // legacy wire format (flag field without a type field) parses as kTopology.
        kTopology = 1,
        kAccounting,
    };

    /**
     * Parses the MetaType from a given type name.
     *
     * Throws a user exception if the provided name is not a recognized name as argument to $meta.
     */
    static DocumentMetadataFields::MetaType parseMetaType(std::string_view name);

    static std::string_view serializeMetaType(DocumentMetadataFields::MetaType type);

    /**
     * Parses the string form of a change stream control event category. Throws if 'name' is not a
     * recognized category.
     */
    static ChangeStreamControlEventType parseChangeStreamControlEventType(std::string_view name);

    /**
     * Returns the string form of a change stream control event category, used at the BSON
     * metadata wire boundary.
     */
    static std::string_view serializeChangeStreamControlEventType(
        ChangeStreamControlEventType type);

    /**
     * Returns true if 'name' is a recognized metadata name that can be parsed by parseMetaType().
     */
    static bool isValidMetaType(std::string_view name);

    /**
     * Returns true if this metadata value produces score metadata.
     */
    static bool isScoreProducingMetaType(std::string_view name);

    /**
     * Returns true if this metadata value produces scoreDetails metadata.
     */
    static bool isScoreDetailsProducingMetaType(std::string_view name);

    /**
     * Reads serialized metadata out of 'buf', and uses it to populate 'out'. Expects 'buf' to have
     * been written to by a previous call to serializeForSorter(). It is illegal to pass a null
     * pointer for 'out'.
     */
    static void deserializeForSorter(BufReader& buf, DocumentMetadataFields* out);

    /**
     * Converts a Value representing an in-memory sort key to a BSONArray representing a serialized
     * sort key. If 'isSingleElementKey' is true, returns a BSONArray with 'value' as its only
     * element. Otherwise, converts 'value' (which is expected to be an Array) to a BSONArray. Any
     * Value elements whose value is "missing" get converted to BSONNull.
     */
    static BSONArray serializeSortKey(bool isSingleElementKey, const Value& value);

    /**
     * Converts a BSONObj representing a serialized sort key into a Value, which we use for
     * in-memory comparisons. BSONObj {'': 1, '': [2, 3]} becomes Value [1, [2, 3]].
     */
    static Value deserializeSortKey(bool isSingleElementKey, const BSONObj& bsonSortKey);

    /**
     * Given a metadata type, return a (debug) string representation.
     */
    static const char* typeNameToDebugString(DocumentMetadataFields::MetaType type);

    /**
     * Constructs a new DocumentMetadataFields in an uninitialized state.
     */
    DocumentMetadataFields() = default;

    DocumentMetadataFields(const DocumentMetadataFields& other);
    DocumentMetadataFields& operator=(const DocumentMetadataFields& other);

    DocumentMetadataFields(DocumentMetadataFields&& other);
    DocumentMetadataFields& operator=(DocumentMetadataFields&& other);

    /**
     * For all metadata fields that 'other' has but 'this' does not have, copies these fields from
     * 'other' to 'this'.
     */
    void mergeWith(const DocumentMetadataFields& other);

    /**
     * Copies all metadata fields that are present in 'other' from 'other' to 'this', overwriting
     * values already present in 'this'.
     *
     * This differs slightly from the copy assignment operator. Copy-assignment will cause 'this' to
     * equal 'other' exactly. This operation, on the other hand, leaves the metadata fields from
     * 'this' which are not present in 'other' unmodified.
     */
    void copyFrom(const DocumentMetadataFields& other);

    /**
     * Returns an estimate in bytes of the size of the underlying metadata, which is held at a
     * distance by this object. The size of this object is not incorporated in the estimate.
     */
    size_t getApproximateSize() const;

    /**
     * Returns true if this object is in an initialized state and may hold metadata.
     */
    operator bool() const {
        return static_cast<bool>(_holder);
    }

    /**
     * Sets the given MetaType field to the Value provided.
     *
     * Throws a user exception if the type of the Value is not compatible with the type held in the
     * metadata holder.
     *
     * The sort key cannot be set using this method since it must also be specified if the sort key
     * is a single element sort key.
     */
    void setMetaFieldFromValue(MetaType type, Value val);

    bool hasTextScore() const {
        return _holder && _holder->metaFields.test(MetaType::kTextScore);
    }

    double getTextScore() const {
        tassert(11103304, "textScore must be present in metadata", hasTextScore());
        return _holder->textScore;
    }

    void setTextScore(double score) {
        _setCommon(MetaType::kTextScore);
        _holder->textScore = score;
        // The 'score' metadata field is also set, with the value of the 'textScore'.
        setScore(score);
    }

    bool hasRandVal() const {
        return _holder && _holder->metaFields.test(MetaType::kRandVal);
    }

    double getRandVal() const {
        tassert(11103305, "randVal must be present in metadata", hasRandVal());
        return _holder->randVal;
    }

    void setRandVal(double val) {
        _setCommon(MetaType::kRandVal);
        _holder->randVal = val;
    }

    bool hasSortKey() const {
        return _holder && _holder->metaFields.test(MetaType::kSortKey);
    }

    Value getSortKey() const {
        tassert(9973200, "Attempt to get sort key which has not been populated", hasSortKey());
        return _holder->sortKey;
    }

    void setSortKey(Value sortKey, bool isSingleElementKey) {
        _setCommon(MetaType::kSortKey);
        _holder->isSingleElementKey = isSingleElementKey;
        _holder->sortKey = std::move(sortKey);
    }

    bool isSingleElementKey() const {
        return _holder && _holder->isSingleElementKey;
    }

    bool hasGeoNearDistance() const {
        return _holder && _holder->metaFields.test(MetaType::kGeoNearDist);
    }

    double getGeoNearDistance() const {
        tassert(11103314, "geoNearDistance must be present in metadata", hasGeoNearDistance());
        return _holder->geoNearDistance;
    }

    void setGeoNearDistance(double dist) {
        _setCommon(MetaType::kGeoNearDist);
        _holder->geoNearDistance = dist;
    }

    bool hasGeoNearPoint() const {
        return _holder && _holder->metaFields.test(MetaType::kGeoNearPoint);
    }

    Value getGeoNearPoint() const {
        tassert(11103306, "geoNearPoint must be present in metadata", hasGeoNearPoint());
        return _holder->geoNearPoint;
    }

    void setGeoNearPoint(Value point) {
        _setCommon(MetaType::kGeoNearPoint);
        _holder->geoNearPoint = std::move(point);
    }

    bool hasSearchScore() const {
        return _holder && _holder->metaFields.test(MetaType::kSearchScore);
    }

    double getSearchScore() const {
        tassert(11103307, "searchScore must be present in metadata", hasSearchScore());
        return _holder->searchScore;
    }

    void setSearchScore(double score) {
        _setCommon(MetaType::kSearchScore);
        _holder->searchScore = score;
        // The 'score' metadata field is also set, with the value of the 'searchScore'.
        setScore(score);
    }

    bool hasSearchHighlights() const {
        return _holder && _holder->metaFields.test(MetaType::kSearchHighlights);
    }

    Value getSearchHighlights() const {
        tassert(11103308, "searchHighlights must be present in metadata", hasSearchHighlights());
        return _holder->searchHighlights;
    }

    void setSearchHighlights(Value highlights) {
        _setCommon(MetaType::kSearchHighlights);
        _holder->searchHighlights = highlights;
    }

    bool hasIndexKey() const {
        return _holder && _holder->metaFields.test(MetaType::kIndexKey);
    }

    BSONObj getIndexKey() const {
        tassert(11103315, "indexKey must be present in metadata", hasIndexKey());
        return _holder->indexKey;
    }

    void setIndexKey(BSONObj indexKey) {
        _setCommon(MetaType::kIndexKey);
        _holder->indexKey = indexKey.getOwned();
    }

    bool hasRecordId() const {
        return _holder && _holder->metaFields.test(MetaType::kRecordId);
    }

    RecordId getRecordId() const {
        tassert(11103309, "recordId must be present in metadata", hasRecordId());
        return _holder->recordId;
    }

    void setRecordId(RecordId rid) {
        _setCommon(MetaType::kRecordId);
        _holder->recordId = std::move(rid);
    }

    bool hasSearchScoreDetails() const {
        return _holder && _holder->metaFields.test(MetaType::kSearchScoreDetails);
    }

    BSONObj getSearchScoreDetails() const {
        tassert(
            11103310, "searchScoreDetails must be present in metadata", hasSearchScoreDetails());
        return _holder->searchScoreDetails;
    }

    void setSearchScoreDetails(BSONObj details) {
        _setCommon(MetaType::kSearchScoreDetails);
        _holder->searchScoreDetails = details.getOwned();
        // The 'scoreDetails' metadata field is also set. The Value constructor takes an owned copy
        // of details.
        setScoreDetails(Value(details));
    }

    bool hasSearchRootDocumentId() const {
        return _holder && _holder->metaFields.test(MetaType::kSearchRootDocumentId);
    }

    Value getSearchRootDocumentId() const {
        tassert(11103311,
                "searchRootDocumentId must be present in metadata",
                hasSearchRootDocumentId());
        return _holder->searchRootDocumentId;
    }

    void setSearchRootDocumentId(Value rootDocId) {
        _setCommon(MetaType::kSearchRootDocumentId);
        _holder->searchRootDocumentId = std::move(rootDocId);
    }


    bool hasTimeseriesBucketMinTime() const {
        return _holder && _holder->metaFields.test(MetaType::kTimeseriesBucketMinTime);
    }

    Date_t getTimeseriesBucketMinTime() const {
        tassert(6850100,
                "Document must have timeseries bucket min time metadata field set",
                hasTimeseriesBucketMinTime());
        return _holder->timeseriesBucketMinTime;
    }

    void setTimeseriesBucketMinTime(Date_t time) {
        _setCommon(MetaType::kTimeseriesBucketMinTime);
        _holder->timeseriesBucketMinTime = time;
    }

    bool hasTimeseriesBucketMaxTime() const {
        return _holder && _holder->metaFields.test(MetaType::kTimeseriesBucketMaxTime);
    }

    Date_t getTimeseriesBucketMaxTime() const {
        tassert(6850101,
                "Document must have timeseries bucket max time metadata field set",
                hasTimeseriesBucketMaxTime());
        return _holder->timeseriesBucketMaxTime;
    }

    void setTimeseriesBucketMaxTime(Date_t time) {
        _setCommon(MetaType::kTimeseriesBucketMaxTime);
        _holder->timeseriesBucketMaxTime = time;
    }

    bool hasSearchSortValues() const {
        return _holder && _holder->metaFields.test(MetaType::kSearchSortValues);
    }

    BSONObj getSearchSortValues() const {
        tassert(7320401, "Document must have $searchSortValues set", hasSearchSortValues());
        return _holder->searchSortValues;
    }

    void setSearchSortValues(BSONObj vals) {
        _setCommon(MetaType::kSearchSortValues);
        _holder->searchSortValues = vals.getOwned();
    }

    bool hasVectorSearchScore() const {
        return _holder && _holder->metaFields.test(MetaType::kVectorSearchScore);
    }

    double getVectorSearchScore() const {
        tassert(7828400, "vectorSearchScore must be present in metadata", hasVectorSearchScore());
        return _holder->vectorSearchScore;
    }

    void setVectorSearchScore(double vectorSearchScore) {
        _setCommon(MetaType::kVectorSearchScore);
        _holder->vectorSearchScore = vectorSearchScore;
        // The 'score' metadata field is also set, with the value of the 'vectorSearchScore'.
        setScore(vectorSearchScore);
    }

    bool hasSearchSequenceToken() const {
        return _holder && _holder->metaFields.test(MetaType::kSearchSequenceToken);
    }

    Value getSearchSequenceToken() const {
        tassert(
            11103312, "searchSequenceToken must be present in metadata", hasSearchSequenceToken());
        return _holder->searchSequenceToken;
    }

    void setSearchSequenceToken(Value details) {
        _setCommon(MetaType::kSearchSequenceToken);
        _holder->searchSequenceToken = details;
    }

    bool hasScore() const {
        return _holder && _holder->metaFields.test(MetaType::kScore);
    }

    double getScore() const {
        tassert(9484100, "score must be present in metadata", hasScore());
        return _holder->score;
    }

    void setScore(double score);

    bool hasScoreDetails() const {
        return _holder && _holder->metaFields.test(MetaType::kScoreDetails);
    }

    Value getScoreDetails() const {
        tassert(9679301, "score details must be present in metadata", hasScoreDetails());
        return _holder->scoreDetails;
    }

    void setScoreDetails(Value scoreDetails);

    /**
     * This sets 'scoreDetails' and retrieves the "value" field from 'scoreDetails' to set the
     * 'score' meta field as well.
     *
     * This is the default way to set 'scoreDetails' (for example, this is used for
     * {$setMetadata: kScoreDetails}), and will tassert if the "value" field isn't present.
     * However, setting 'scoreDetails' via 'searchScoreDetails' will just go through
     * setScoreDetails() without setting the 'score' too.
     */
    void setScoreAndScoreDetails(Value scoreDetails);

    bool hasStream() const {
        return _holder && _holder->metaFields.test(MetaType::kStream);
    }

    void setStream(Value value) {
        _setCommon(MetaType::kStream);
        _holder->stream = std::move(value);
    }

    Value getStream() const {
        tassert(9484101, "stream must be present in metadata", hasStream());
        return _holder->stream;
    }

    bool isChangeStreamControlEvent() const {
        return _holder && _holder->metaFields.test(MetaType::kChangeStreamControlEvent);
    }

    ChangeStreamControlEventType getChangeStreamControlEventType() const {
        tassert(13766400,
                "change stream control event type must be present in metadata",
                isChangeStreamControlEvent());
        return _holder->changeStreamControlEventType;
    }

    /**
     * Marks this metadata as belonging to a change stream control event of the given category.
     * This is the only way to set the category; there is no default argument so that a control
     * event without a category is unrepresentable.
     */
    void setChangeStreamControlEvent(ChangeStreamControlEventType type) {
        _setCommon(MetaType::kChangeStreamControlEvent);
        _holder->changeStreamControlEventType = type;
    }

    bool hasChangeStreamResumeGapTimestamp() const {
        return _holder && _holder->metaFields.test(MetaType::kChangeStreamResumeGapTimestamp);
    }

    /**
     * The earliest surviving oplog timestamp of a server-synthesized resume-gap error event, set
     * only by the server-internal stage which synthesizes the gap. Router-side topology stages
     * retarget at this timestamp; user reshaping stages cannot forge or strip it. Not settable
     * via $setMetadata.
     */
    Timestamp getChangeStreamResumeGapTimestamp() const {
        tassert(13924600,
                "change stream resume gap timestamp must be present in metadata",
                hasChangeStreamResumeGapTimestamp());
        return _holder->changeStreamResumeGapTimestamp;
    }

    void setChangeStreamResumeGapTimestamp(Timestamp timestamp) {
        _setCommon(MetaType::kChangeStreamResumeGapTimestamp);
        _holder->changeStreamResumeGapTimestamp = timestamp;
    }

    void serializeForSorter(BufBuilder& buf) const;

    bool isModified() const {
        return _modified;
    }

    /**
     * Sets the 'modified' flag to the given value. Necessary for implementing a lazy load
     * optimization for the contained mutable 'DocumentMetadataFields' instance inside the
     * 'Document' class.
     */
    void setModified(bool newValue) {
        _modified = newValue;
    }

    friend bool operator==(const DocumentMetadataFields& lhs, const DocumentMetadataFields& rhs);

private:
    inline void _setCommon(MetaType mt) {
        if (!_holder) {
            _holder = std::make_unique<MetadataHolder>();
        }
        _holder->metaFields.set(mt);
        _modified = true;
    }

    // A simple data struct housing all possible metadata fields.
    struct MetadataHolder {
        std::bitset<MetaType::kNumFields> metaFields;

        // True when the sort key corresponds to a single-element sort pattern, meaning that
        // comparisons should treat the sort key value as a single element, even if it is an array.
        // Only relevant when 'kSortKey' is set.
        bool isSingleElementKey;

        double textScore{0.0};
        double randVal{0.0};
        Value sortKey;
        double geoNearDistance{0.0};
        Value geoNearPoint;
        double searchScore{0.0};
        Value searchHighlights;
        BSONObj indexKey;
        RecordId recordId;
        BSONObj searchScoreDetails;
        Value searchRootDocumentId;
        Date_t timeseriesBucketMinTime;
        Date_t timeseriesBucketMaxTime;
        BSONObj searchSortValues;
        double vectorSearchScore{0.0};
        Value searchSequenceToken;
        double score{0.0};
        // scoreDetails expects a Document as the underlying type, but to avoid dependency cycles,
        // it's easier to store as Value.
        Value scoreDetails;
        // Stream processing related metadata. Only set in Atlas Stream Processing.
        Value stream;

        // Category of a change stream control event. Only meaningful when
        // 'kChangeStreamControlEvent' is set in 'metaFields'.
        ChangeStreamControlEventType changeStreamControlEventType{
            ChangeStreamControlEventType::kTopology};

        // Earliest surviving oplog timestamp of a server-synthesized resume-gap error event. Only
        // meaningful when 'kChangeStreamResumeGapTimestamp' is set in 'metaFields'.
        Timestamp changeStreamResumeGapTimestamp;

        bool operator==(const MetadataHolder& other) const;
    };

    // Null until the first setter is called, at which point a MetadataHolder struct is allocated.
    std::unique_ptr<MetadataHolder> _holder;

    // This flag is set to true anytime a 'DocumentMetadataFields' instance is modified. It is used
    // to optimize document conversion to BSON with metadata; i.e. if there are no modifications we
    // can directly return the underlying BSON.
    bool _modified{false};
};

bool operator==(const DocumentMetadataFields& lhs, const DocumentMetadataFields& rhs);

bool operator!=(const DocumentMetadataFields& lhs, const DocumentMetadataFields& rhs);

using QueryMetadataBitSet = std::bitset<DocumentMetadataFields::MetaType::kNumFields>;

// Prints the metadata's name to the given stream.
std::ostream& operator<<(std::ostream& stream, DocumentMetadataFields::MetaType type);
StringBuilder& operator<<(StringBuilder& sb, DocumentMetadataFields::MetaType type);
}  // namespace mongo
