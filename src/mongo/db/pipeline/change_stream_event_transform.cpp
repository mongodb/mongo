// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/pipeline/change_stream_event_transform.h"

#include "mongo/bson/bsontypes.h"
#include "mongo/bson/timestamp.h"
#include "mongo/db/change_stream_metrics_util.h"
#include "mongo/db/database_name.h"
#include "mongo/db/exec/document_value/document_metadata_fields.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/namespace_string_util.h"
#include "mongo/db/pipeline/change_stream.h"
#include "mongo/db/pipeline/change_stream_document_diff_parser.h"
#include "mongo/db/pipeline/change_stream_hashed_field_accessors.h"
#include "mongo/db/pipeline/change_stream_helpers.h"
#include "mongo/db/pipeline/change_stream_preimage_gen.h"
#include "mongo/db/pipeline/document_source_change_stream.h"
#include "mongo/db/pipeline/resume_token.h"
#include "mongo/db/query/query_execution_knobs_gen.h"
#include "mongo/db/repl/oplog_entry.h"
#include "mongo/db/repl/oplog_entry_gen.h"
#include "mongo/db/tenant_id.h"
#include "mongo/db/update/update_oplog_entry_serialization.h"
#include "mongo/db/update/update_oplog_entry_version.h"
#include "mongo/idl/idl_parser.h"
#include "mongo/logv2/log.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/str.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <initializer_list>
#include <string_view>
#include <utility>
#include <vector>

#include <boost/smart_ptr/intrusive_ptr.hpp>
#include <fmt/format.h>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQuery

namespace mongo {
using FieldAccessors = change_stream::HashedFieldAccessors;

using namespace std::literals::string_view_literals;

namespace {
constexpr auto checkValueType = &DocumentSourceChangeStream::checkValueType;
constexpr auto checkValueTypeOrMissing = &DocumentSourceChangeStream::checkValueTypeOrMissing;
constexpr auto resolveResumeToken = &change_stream::resolveResumeTokenFromSpec;

constexpr std::array kBuiltInNoopEvents = {
    DocumentSourceChangeStream::kShardCollectionOpType,
    DocumentSourceChangeStream::kMigrateLastChunkFromShardOpType,
    DocumentSourceChangeStream::kRefineCollectionShardKeyOpType,
    DocumentSourceChangeStream::kReshardCollectionOpType,
    DocumentSourceChangeStream::kReshardBeginOpType,
    DocumentSourceChangeStream::kReshardBlockingWritesOpType,
    DocumentSourceChangeStream::kReshardDoneCatchUpOpType,
    DocumentSourceChangeStream::kEndOfTransactionOpType};

const StringDataSet kOpsWithoutUUID = {
    DocumentSourceChangeStream::kInvalidateOpType,
    DocumentSourceChangeStream::kDropDatabaseOpType,
    DocumentSourceChangeStream::kEndOfTransactionOpType,
};

const StringDataSet kOpsWithoutNs = {
    DocumentSourceChangeStream::kEndOfTransactionOpType,
};

const StringDataSet kOpsWithReshardingUUIDs = {
    DocumentSourceChangeStream::kReshardBeginOpType,
    DocumentSourceChangeStream::kReshardBlockingWritesOpType,
    DocumentSourceChangeStream::kReshardDoneCatchUpOpType,
};

const StringDataSet kPreImageOps = {DocumentSourceChangeStream::kUpdateOpType,
                                    DocumentSourceChangeStream::kReplaceOpType,
                                    DocumentSourceChangeStream::kDeleteOpType};
const StringDataSet kPostImageOps = {DocumentSourceChangeStream::kUpdateOpType};

// Possible collection types, for the "type" field returned by collection / view create events.
enum class CollectionType {
    kCollection,
    kView,
    kTimeseries,
};

// Stringification for CollectionType.
std::string_view toString(CollectionType type) {
    switch (type) {
        case CollectionType::kCollection:
            return "collection"sv;
        case CollectionType::kView:
            return "view"sv;
        case CollectionType::kTimeseries:
            return "timeseries"sv;
    }
    MONGO_UNREACHABLE_TASSERT(8814200);
}

// Determine type of collection / view created, based on oplog entry payload.
// Defaults to 'kCollection', and is changed to kView if "viewOn" field is set, except if "viewOn"
// indicates that it is a timeseries collection. In the latter case kTimeseries is returned.
CollectionType determineCollectionType(const Document& data, const DatabaseName& dbName) {
    Value viewOn = data.getField("viewOn"sv);
    tassert(8814203,
            "'viewOn' should either be missing or a non-empty string",
            viewOn.missing() || viewOn.getType() == BSONType::string);

    const bool isTimeseriesCollection = [&]() {
        if (viewOn.missing()) {
            const bool hasTimeseriesAttribute = !data.getField("timeseries"sv).missing();

            // For backwards compatibility do not classify buckets collections as timeseries.
            const bool isBucketsCollection = [&]() {
                auto createField = data.getField("create"sv);
                if (createField.missing()) {
                    return false;
                }

                return NamespaceStringUtil::deserialize(dbName, createField.getStringData())
                    .isTimeseriesBucketsCollection();
            }();
            return hasTimeseriesAttribute && !isBucketsCollection;
        }

        std::string_view viewOnNss = viewOn.getStringData();
        tassert(8814204, "'viewOn' should be a non-empty string", !viewOnNss.empty());
        return NamespaceStringUtil::deserialize(dbName, viewOnNss).isTimeseriesBucketsCollection();
    }();

    if (isTimeseriesCollection) {
        return CollectionType::kTimeseries;
    } else if (viewOn.missing()) {
        return CollectionType::kCollection;
    } else {
        return CollectionType::kView;
    }
}

// Warns about the usage of an unsupported oplog entry type by logging an error and tasserting.
[[noreturn]] void throwUnsupportedOplogEntryType(const Document& input, std::string error) {
    LOGV2_WARNING(11352602,
                  "Unsupported oplog entry type",
                  "error"_attr = error,
                  "input"_attr = redact(input.toBson()));
    tasserted(11352603,
              str::stream() << "Unsupported oplog entry type, error " << error << ": "
                            << redact(input.toBson()));
}

Document copyDocExceptFields(const Document& source,
                             std::initializer_list<std::string_view> fieldNames) {
    MutableDocument doc(source);
    for (auto fieldName : fieldNames) {
        doc.remove(fieldName);
    }
    return doc.freeze();
}

repl::OpTypeEnum getOplogOpType(const Document& oplog) {
    auto opTypeField = oplog[FieldAccessors::kOpType];
    checkValueType(opTypeField, repl::OplogEntry::kOpTypeFieldName, BSONType::string);
    return idl::deserialize<repl::OpTypeEnum>(opTypeField.getString(),
                                              IDLParserContext("ChangeStreamEntry.op"));
}

Value makeChangeStreamNsField(const NamespaceString& nss) {
    return Value(Document{{"db"sv, nss.dbName().serializeWithoutTenantPrefix_UNSAFE()},
                          {"coll"sv, (nss.coll().empty() ? Value() : Value(nss.coll()))}});
}

void setResumeTokenForEvent(const ResumeTokenData& resumeTokenData, MutableDocument* doc) {
    auto resumeToken = Value(ResumeToken(resumeTokenData).toDocument());
    doc->addField(DocumentSourceChangeStream::kIdField, resumeToken);

    // We set the resume token as the document's sort key in both the sharded and non-sharded cases,
    // since we will subsequently rely upon it to generate a correct postBatchResumeToken.
    constexpr bool isSingleElementKey = true;
    doc->metadata().setSortKey(resumeToken, isSingleElementKey);
}

NamespaceString createNamespaceStringFromOplogEntry(std::string_view ns) {
    return NamespaceStringUtil::deserialize(
        /*tenantId=*/boost::none, ns, SerializationContext::stateDefault());
}

void addTransactionIdFieldsIfPresent(const Document& input, MutableDocument& output) {
    // The lsid and txnNumber may be missing if this is a batched write.
    auto lsid = input[FieldAccessors::kLsid];
    checkValueTypeOrMissing(lsid, DocumentSourceChangeStream::kLsidField, BSONType::object);
    auto txnNumber = input[FieldAccessors::kTxnNumber];
    checkValueTypeOrMissing(
        txnNumber, DocumentSourceChangeStream::kTxnNumberField, BSONType::numberLong);
    // We are careful here not to overwrite existing lsid or txnNumber fields with MISSING.
    if (!txnNumber.missing()) {
        output.addField(DocumentSourceChangeStream::kTxnNumberField, txnNumber);
    }
    if (!lsid.missing()) {
        output.addField(DocumentSourceChangeStream::kLsidField, lsid);
    }
}

}  // namespace

ChangeStreamEventTransformation::ChangeStreamEventTransformation(
    const boost::intrusive_ptr<ExpressionContext>& expCtx,
    const DocumentSourceChangeStreamSpec& spec)
    : _changeStreamSpec(spec), _expCtx(expCtx), _resumeToken(resolveResumeToken(expCtx, spec)) {}

ResumeTokenData ChangeStreamEventTransformation::makeResumeToken(Value tsVal,
                                                                 Value txnOpIndexVal,
                                                                 Value uuidVal,
                                                                 std::string_view operationType,
                                                                 Value documentKey,
                                                                 Value opDescription) const {
    // Resolve the potentially-absent Value arguments to the expected resume token types.
    auto uuid = uuidVal.missing() ? boost::none : boost::optional<UUID>{uuidVal.getUuid()};
    size_t txnOpIndex = txnOpIndexVal.missing() ? 0 : txnOpIndexVal.getLong();
    auto clusterTime = tsVal.getTimestamp();

    // If we have a resume token, we need to match the version with which it was generated until we
    // have surpassed all events against which it may have been compared in the original stream, at
    // which point we can begin generating tokens with our default version. The 'txnOpIndex' only
    // orders events that share the same 'clusterTime', so an event with an older 'clusterTime'
    // (which a backfill can observe) has not surpassed the resume token, regardless of its
    // 'txnOpIndex'.
    const bool didSurpassResumeToken = clusterTime > _resumeToken.clusterTime ||
        (clusterTime == _resumeToken.clusterTime && txnOpIndex > _resumeToken.txnOpIndex);
    const auto version =
        didSurpassResumeToken ? _expCtx->getChangeStreamTokenVersion() : _resumeToken.version;

    // Construct and return the final resume token.
    return {clusterTime, version, txnOpIndex, uuid, operationType, documentKey, opDescription};
}

ChangeStreamDefaultEventTransformation::ChangeStreamDefaultEventTransformation(
    const boost::intrusive_ptr<ExpressionContext>& expCtx,
    const DocumentSourceChangeStreamSpec& spec)
    : ChangeStreamEventTransformation(expCtx, spec),
      _supportedEvents(buildSupportedEvents()),
      // Determine whether the user requested a point-in-time pre-image, which will affect this
      // stage's output.
      _preImageRequested(_changeStreamSpec.getFullDocumentBeforeChange() !=
                         FullDocumentBeforeChangeModeEnum::kOff),
      // Determine whether the user requested a point-in-time post-image, which will affect this
      // stage's output.
      _postImageRequested(_changeStreamSpec.getFullDocument() ==
                              FullDocumentModeEnum::kWhenAvailable ||
                          _changeStreamSpec.getFullDocument() == FullDocumentModeEnum::kRequired),
      _emitFromMigrateField(_changeStreamSpec.getShowMigrationEvents() &&
                            changeStreamsEmitFromMigrate.loadRelaxed()) {}

ChangeStreamEventTransformation::SupportedEvents
ChangeStreamDefaultEventTransformation::buildSupportedEvents() const {
    ChangeStreamEventTransformation::SupportedEvents result;

    // Check if field 'supportedEvents' is present, and handle it if so.
    if (auto supportedEvents = _changeStreamSpec.getSupportedEvents()) {
        // Ensure that event names in 'supportedEvents' are unique.
        for (auto&& supportedEvent : *supportedEvents) {
            uassert(10498500,
                    "Expecting valid, unique event names in 'supportedEvents'",
                    !supportedEvent.empty() && result.insert(supportedEvent).second);
        }
    }

    // Add built-in sharding events to list of noop events we need to handle.
    result.insert(kBuiltInNoopEvents.begin(), kBuiltInNoopEvents.end());

    LOGV2_DEBUG(10743903,
                3,
                "default change stream transformation supports the following dynamic events",
                "supportedEvents"_attr = result);

    return result;
}

std::set<std::string> ChangeStreamDefaultEventTransformation::getFieldNameDependencies() const {
    // Fields that are accessed by default.
    std::set<std::string> accessedFields = {
        std::string{repl::OplogEntry::kOpTypeFieldName},
        std::string{repl::OplogEntry::kTimestampFieldName},
        std::string{repl::OplogEntry::kNssFieldName},
        std::string{repl::OplogEntry::kUuidFieldName},
        std::string{repl::OplogEntry::kObjectFieldName},
        std::string{repl::OplogEntry::kObject2FieldName},
        std::string{repl::OplogEntry::kSessionIdFieldName},
        std::string{repl::OplogEntry::kTxnNumberFieldName},
        std::string{DocumentSourceChangeStream::kTxnOpIndexField},
        std::string{repl::OplogEntry::kWallClockTimeFieldName}};

    // Fields that are only accessed when pre- or post-images are selected.
    if (_preImageRequested || _postImageRequested) {
        accessedFields.insert(std::string{DocumentSourceChangeStream::kApplyOpsIndexField});
        accessedFields.insert(std::string{DocumentSourceChangeStream::kApplyOpsTsField});
    }

    // 'fromMigrate' field is only accessed if the change stream is opened with the flag
    // 'showMigrationEvents' and the server parameter 'changeStreamsEmitFromMigrate' is enabled.
    if (_emitFromMigrateField) {
        accessedFields.insert(std::string{DocumentSourceChangeStream::kFromMigrateField});
    }

    // The commit timestamp is only needed if the change stream is opened with the flag
    // 'showCommitTimestamp'.
    if (_changeStreamSpec.getShowCommitTimestamp()) {
        accessedFields.insert(std::string{DocumentSourceChangeStream::kCommitTimestampField});
    }

    return accessedFields;
}

Document ChangeStreamDefaultEventTransformation::applyTransformation(const Document& input) const {
    // Extract the fields we need.
    Value ts = input[FieldAccessors::kTimestamp];
    Value ns = input[FieldAccessors::kNss];
    checkValueType(ns, repl::OplogEntry::kNssFieldName, BSONType::string);
    Value uuid = input[FieldAccessors::kUuid];

    const auto opType = [&]() -> repl::OpTypeEnum {
        try {
            return getOplogOpType(input);
        } catch (const DBException& ex) {
            // If parsing the oplog entry type failed, bail out.
            throwUnsupportedOplogEntryType(input, ex.toString());
        }
    }();

    NamespaceString nss = createNamespaceStringFromOplogEntry(ns.getStringData());

    // Non-replace updates have the _id in field "o2".
    std::string_view operationType;
    Value fullDocument;
    Value updateDescription;
    Value documentKey;

    // Used to populate the 'operationDescription' output field and also to build the resumeToken
    // for some events. Note that any change to the 'operationDescription' for existing events can
    // break changestream resumability between different mongod versions and should thus be avoided!
    Value operationDescription;
    Value stateBeforeChange;

    // Optional value containing the namespace type for changestream create events. This will be
    // emitted as 'nsType' field if non-empty.
    std::string_view nsType;

    // By default, all events returned from here should populate their UUID field. This requirement
    // can be overriden for specific event types below.
    bool requireUUID = true;

    bool shouldAddOperationDescriptionField = _changeStreamSpec.getShowExpandedEvents();

    MutableDocument doc;

    switch (opType) {
        case repl::OpTypeEnum::kInsert: {
            operationType = DocumentSourceChangeStream::kInsertOpType;
            fullDocument = input[FieldAccessors::kObject];
            documentKey = input[FieldAccessors::kObject2];

            // For oplog entries written on an older version of the server (before 5.3), the
            // documentKey may be missing. This is an unlikely scenario to encounter on a post 6.0
            // node. We just default to _id as the only document key field for this case.
            if (documentKey.missing()) {
                documentKey = Value(Document{{"_id", fullDocument["_id"sv]}});
            }
            break;
        }
        case repl::OpTypeEnum::kDelete: {
            operationType = DocumentSourceChangeStream::kDeleteOpType;
            documentKey = input[FieldAccessors::kObject];
            break;
        }
        case repl::OpTypeEnum::kUpdate: {
            Value oField = input[FieldAccessors::kObject];
            Value id = oField["_id"sv];

            // The version of oplog entry format. 1 or missing value indicates the old format. 2
            // indicates the delta oplog entry.
            Value oplogVersion = oField[kUpdateOplogEntryVersionFieldName];

            // Check that the oplog entry format is as expected:
            // - if there is an '_id' field, it is a replace.
            // - if there is no '_id' field and the '$v' is 2, it is a delta (diff) update.
            // If there is no '_id' field and the '$v' is not 2, it is an old-style modifier
            // update. This is unsupported.
            // It is important to check for '_id' field first, because a replacement style update
            // can still have a '$v' field in the object.
            const bool isUpdateEntry = id.missing();
            uassert(
                6741200,
                str::stream() << "Expected _id field, or $v field missing, or $v equal to "
                              << static_cast<int>(UpdateOplogEntryVersion::kDeltaV2)
                              << " (kDeltaV2), but got oplog version $v: "
                              << oplogVersion.toString(),
                !isUpdateEntry ||
                    (!oplogVersion.missing() && oplogVersion.getType() == BSONType::numberInt &&
                     oplogVersion.getInt() == static_cast<int>(UpdateOplogEntryVersion::kDeltaV2)));

            if (isUpdateEntry) {
                // Parsing the delta oplog entry.
                operationType = DocumentSourceChangeStream::kUpdateOpType;
                Value diffObj = oField[update_oplog_entry::kDiffObjectFieldName];
                checkValueType(diffObj,
                               fmt::format("{}.{}",
                                           repl::OplogEntry::kObjectFieldName,
                                           update_oplog_entry::kDiffObjectFieldName),
                               BSONType::object);

                if (_changeStreamSpec.getShowRawUpdateDescription()) {
                    updateDescription = oField;
                } else {
                    auto deltaDesc = change_stream_document_diff_parser::parseDiff(
                        diffObj.getDocument().toBson());

                    // If the 'showExpandedEvents' flag is set, the update description will also
                    // contain the 'disambiguatedPaths' sub-field. The field will not be emitted
                    // otherwise.
                    if (_changeStreamSpec.getShowExpandedEvents()) {
                        updateDescription = Value(Document{
                            {"updatedFields", std::move(deltaDesc.updatedFields)},
                            {"removedFields", std::move(deltaDesc.removedFields)},
                            {"truncatedArrays", std::move(deltaDesc.truncatedArrays)},
                            {"disambiguatedPaths", std::move(deltaDesc.disambiguatedPaths)}});
                    } else {
                        updateDescription = Value(
                            Document{{"updatedFields", std::move(deltaDesc.updatedFields)},
                                     {"removedFields", std::move(deltaDesc.removedFields)},
                                     {"truncatedArrays", std::move(deltaDesc.truncatedArrays)}});
                    }
                }
            } else {
                // Replace.
                operationType = DocumentSourceChangeStream::kReplaceOpType;
                fullDocument = oField;
            }

            // Add update modification for post-image computation.
            if (_postImageRequested && operationType == DocumentSourceChangeStream::kUpdateOpType) {
                doc.addField(DocumentSourceChangeStream::kRawOplogUpdateSpecField, oField);
            }
            documentKey = input[FieldAccessors::kObject2];
            break;
        }
        case repl::OpTypeEnum::kCommand: {
            const auto oField = input[FieldAccessors::kObject].getDocument();
            if (auto nssField = oField.getField("drop"sv); !nssField.missing()) {
                operationType = DocumentSourceChangeStream::kDropCollectionOpType;

                // The "o.drop" field will contain the actual collection name.
                nss = NamespaceStringUtil::deserialize(nss.dbName(), nssField.getStringData());
            } else if (auto nssField = oField.getField("renameCollection"sv); !nssField.missing()) {
                operationType = DocumentSourceChangeStream::kRenameCollectionOpType;

                // The "o.renameCollection" field contains the namespace of the original collection.
                nss = createNamespaceStringFromOplogEntry(nssField.getStringData());

                // The "to" field contains the target namespace for the rename.
                const auto renameTargetNss =
                    createNamespaceStringFromOplogEntry(oField["to"sv].getStringData());
                const auto renameTarget = makeChangeStreamNsField(renameTargetNss);

                // The 'to' field predates the 'operationDescription' field which was added in 5.3.
                // We keep the top-level 'to' field for backwards-compatibility.
                doc.addField(DocumentSourceChangeStream::kRenameTargetNssField, renameTarget);

                // Include full details of the rename in 'operationDescription'.
                MutableDocument opDescBuilder(
                    copyDocExceptFields(oField, {"renameCollection"sv, "stayTemp"sv}));
                opDescBuilder.setField(DocumentSourceChangeStream::kRenameTargetNssField,
                                       renameTarget);
                operationDescription = opDescBuilder.freezeToValue();
            } else if (!oField.getField("dropDatabase"sv).missing()) {
                operationType = DocumentSourceChangeStream::kDropDatabaseOpType;

                // Extract the database name from the namespace field and leave the collection name
                // empty.
                nss = NamespaceString(nss.dbName());
            } else if (auto nssField = oField.getField("create"sv); !nssField.missing()) {
                operationType = DocumentSourceChangeStream::kCreateOpType;
                nss = NamespaceStringUtil::deserialize(nss.dbName(), nssField.getStringData());
                // 'recordIdsReplicated' is an internal, non-user-facing collection property that
                // must not be exposed in the change stream event. Emitting it would make the
                // 'operationDescription' unusable as a 'create' command on destinations that do
                // not recognize the field.
                Document opDesc =
                    copyDocExceptFields(oField, {"create"sv, "recordIdsReplicated"sv});
                operationDescription = Value(opDesc);

                // Populate 'nsType' field with collection type.
                auto collectionType = determineCollectionType(oField, nss.dbName());
                tassert(8814201,
                        "'nsType' field should always resolve to 'collection' or 'timeseries' for "
                        "collection creation event",
                        collectionType == CollectionType::kCollection ||
                            collectionType == CollectionType::kTimeseries);
                nsType = toString(collectionType);
            } else if (auto nssField = oField.getField("createIndexes"sv); !nssField.missing()) {
                operationType = DocumentSourceChangeStream::kCreateIndexesOpType;
                nss = NamespaceStringUtil::deserialize(nss.dbName(), nssField.getStringData());
                // Wrap the index spec in an "indexes" array for consistency with commitIndexBuild.
                auto indexSpec = Value(copyDocExceptFields(oField, {"createIndexes"sv}));
                operationDescription = Value(Document{{"indexes", std::vector<Value>{indexSpec}}});
            } else if (auto nssField = oField.getField("commitIndexBuild"sv); !nssField.missing()) {
                operationType = DocumentSourceChangeStream::kCreateIndexesOpType;
                nss = NamespaceStringUtil::deserialize(nss.dbName(), nssField.getStringData());
                operationDescription = Value(Document{{"indexes", oField.getField("indexes"sv)}});
            } else if (auto nssField = oField.getField("startIndexBuild"sv); !nssField.missing()) {
                operationType = DocumentSourceChangeStream::kStartIndexBuildOpType;
                nss = NamespaceStringUtil::deserialize(nss.dbName(), nssField.getStringData());
                operationDescription = Value(Document{{"indexes", oField.getField("indexes"sv)}});
            } else if (auto nssField = oField.getField("abortIndexBuild"sv); !nssField.missing()) {
                operationType = DocumentSourceChangeStream::kAbortIndexBuildOpType;
                nss = NamespaceStringUtil::deserialize(nss.dbName(), nssField.getStringData());
                operationDescription = Value(Document{{"indexes", oField.getField("indexes"sv)}});
            } else if (auto nssField = oField.getField("dropIndexes"sv); !nssField.missing()) {
                const auto o2Field = input[FieldAccessors::kObject2].getDocument();
                operationType = DocumentSourceChangeStream::kDropIndexesOpType;
                nss = NamespaceStringUtil::deserialize(nss.dbName(), nssField.getStringData());
                // Wrap the index spec in an "indexes" array for consistency with createIndexes
                // and commitIndexBuild.
                auto indexSpec = Value(copyDocExceptFields(o2Field, {"dropIndexes"sv}));
                operationDescription = Value(Document{{"indexes", std::vector<Value>{indexSpec}}});
            } else if (auto nssField = oField.getField("collMod"sv); !nssField.missing()) {
                operationType = DocumentSourceChangeStream::kModifyOpType;
                nss = NamespaceStringUtil::deserialize(nss.dbName(), nssField.getStringData());
                operationDescription = Value(copyDocExceptFields(oField, {"collMod"sv}));

                const auto o2Field = input[FieldAccessors::kObject2].getDocument();
                stateBeforeChange = Value(
                    Document{{"collectionOptions", o2Field.getField("collectionOptions_old"sv)},
                             {"indexOptions", o2Field.getField("indexOptions_old"sv)}});
            } else if (auto timeseriesCollName =
                           oField.getField("upgradeDowngradeViewlessTimeseries"sv);
                       !timeseriesCollName.missing()) {
                operationType = DocumentSourceChangeStream::kRenameCollectionOpType;

                auto bucketsNss = NamespaceStringUtil::deserialize(
                                      nss.dbName(), timeseriesCollName.getStringData())
                                      .makeTimeseriesBucketsNamespace();
                auto regularNss = NamespaceStringUtil::deserialize(
                    nss.dbName(), timeseriesCollName.getStringData());

                NamespaceString renameTargetNss;
                if (oField.getField("isUpgrade"sv).getBool()) {
                    nss = bucketsNss;
                    renameTargetNss = regularNss;
                } else {
                    nss = regularNss;
                    renameTargetNss = bucketsNss;
                }

                // The "to" field contains the target namespace for the rename.
                const auto renameTarget = makeChangeStreamNsField(renameTargetNss);
                doc.addField(DocumentSourceChangeStream::kRenameTargetNssField, renameTarget);

                // Include full details of the rename in 'operationDescription'.
                MutableDocument opDescBuilder;
                opDescBuilder.setField(DocumentSourceChangeStream::kRenameTargetNssField,
                                       renameTarget);
                operationDescription = opDescBuilder.freezeToValue();
            } else {
                // We should never see an unknown command.
                LOGV2_WARNING(11352604,
                              "Unsupported command type found in command oplog entry",
                              "oField"_attr = redact(oField.toBson()));
                tasserted(11352605,
                          str::stream() << "Unsupported command type found in command oplog entry "
                                        << oField.toString());
            }

            // Make sure the result doesn't have a document key.
            documentKey = Value();
            break;
        }
        case repl::OpTypeEnum::kNoop: {
            const auto o2Field = input[FieldAccessors::kObject2].getDocument();

            // Check for dynamic events that were specified via the 'supportedEvents' change stream
            // parameter.
            // This also checks for some hard-coded sharding-related events.
            if (const auto& result = handleSupportedEvent(o2Field)) {
                // Apply returned event name and operationDescription.
                operationType = result->opType;
                operationDescription = result->opDescription;
                shouldAddOperationDescriptionField |= !result->isBuiltInEvent;

                // Check if the 'reshardingUUID' field needs to be added to the event.
                if (kOpsWithReshardingUUIDs.contains(operationType)) {
                    doc.addField(DocumentSourceChangeStream::kReshardingUuidField,
                                 o2Field[DocumentSourceChangeStream::kReshardingUuidField]);
                }

                // The user-visible 'endOfTransaction' event is assembled by the shared helper the
                // router-side synthesis stage also uses, so the shard-side and router-side paths
                // cannot drift apart. The transaction identity is carried by the entry's 'o2'
                // session fields.
                if (operationType == DocumentSourceChangeStream::kEndOfTransactionOpType) {
                    auto resumeTokenData = makeResumeToken(ts,
                                                           input[FieldAccessors::kTxnOpIndex],
                                                           uuid,
                                                           operationType,
                                                           Value(),
                                                           operationDescription);
                    boost::optional<Timestamp> commitTimestamp;
                    if (_changeStreamSpec.getShowCommitTimestamp()) {
                        if (auto value = input[FieldAccessors::kCommitTimestamp];
                            value.getType() == BSONType::timestamp) {
                            commitTimestamp = value.getTimestamp();
                        }
                    }

                    // Tolerate a malformed 'o2.endOfTransaction' entry that omits the transaction
                    // identity: validate the type when present and omit the fields otherwise, as
                    // the generic path does for other oplog fields, rather than failing the stream
                    // with an invariant.
                    boost::optional<LogicalSessionId> lsid;
                    if (const auto value = o2Field[FieldAccessors::kLsid]; !value.missing()) {
                        checkValueType(
                            value, DocumentSourceChangeStream::kLsidField, BSONType::object);
                        lsid = LogicalSessionId::parse(value.getDocument().toBson(),
                                                       IDLParserContext("EndOfTransaction"));
                    }
                    boost::optional<TxnNumber> txnNumber;
                    if (const auto value = o2Field[FieldAccessors::kTxnNumber]; !value.missing()) {
                        checkValueType(value,
                                       DocumentSourceChangeStream::kTxnNumberField,
                                       BSONType::numberLong);
                        txnNumber = value.getLong();
                    }

                    const auto wallClockTime = input[FieldAccessors::kWallClockTime];
                    checkValueType(
                        wallClockTime, repl::OplogEntry::kWallClockTimeFieldName, BSONType::date);

                    // The unwind stage's synthesized pseudo-entry reaches this branch exactly once.
                    change_stream::recordChangeEventTransformed(operationType);
                    return change_stream::makeEndOfTransactionChangeEvent(
                        Value(ResumeToken(resumeTokenData).toDocument()),
                        ts.getTimestamp(),
                        wallClockTime.getDate(),
                        lsid,
                        txnNumber,
                        commitTimestamp,
                        _changeStreamSpec.getShowExpandedEvents(),
                        _changeStreamSpec.getShowCommitTimestamp());
                }

                // Configured events do not require the UUID field to be present.
                requireUUID = false;
                break;
            }

            // We should never see an unknown noop entry.
            LOGV2_WARNING(
                11352600, "Invalid noop entry", "o2Field"_attr = redact(o2Field.toBson()));
            tasserted(11352601, str::stream() << "Invalid noop entry " << o2Field.toString());
        }
        case repl::OpTypeEnum::kContainerInsert: {
            // Container insert ('ci') oplog entries should not show up in change streams. They
            // should have been filtered out by the change stream's oplog match filter already.
            tasserted(11888300, "Change stream encountered unexpected 'ci' oplog entry");
        }
        case repl::OpTypeEnum::kContainerUpdate: {
            // Container update ('cu') oplog entries should not show up in change streams. They
            // should have been filtered out by the change stream's oplog match filter already.
            tasserted(12178900, "Change stream encountered unexpected 'cu' oplog entry");
        }
        case repl::OpTypeEnum::kContainerDelete: {
            // Container delete ('cd') oplog entries should not show up in change streams. They
            // should have been filtered out by the change stream's oplog match filter already.
            tasserted(11888301, "Change stream encountered unexpected 'cd' oplog entry");
        }
        case repl::OpTypeEnum::kKeyMaterial: {
            // Key material ('km') oplog entries should not show up in change streams. They
            // should have been filtered out by the change stream's oplog match filter already.
            tasserted(11945200, "Change stream encountered unexpected 'km' oplog entry");
        }
        case repl::OpTypeEnum::kCMKRotation: {
            // CMK rotation ('cmk') oplog entries should not show up in change streams. They
            // should have been filtered out by the change stream's oplog match filter already.
            tasserted(11945201, "Change stream encountered unexpected 'cmk' oplog entry");
        }
        default: {
            // This static_assert is here so that it causes a compile error when new oplog entry
            // types are added without handling/ignoring them in change streams code. In case a new
            // oplog entry type is added and does not need special handling in change streams,
            // simply adjust the number of expected oplog entry types below. If the new oplog entry
            // type needs to be handled in change streams, add it to the code below and also to the
            // change stream oplog match filter.
            constexpr size_t kExpectedOplogEntryTypes = 10;
            static_assert(
                idlEnumCount<repl::OpTypeEnum> == kExpectedOplogEntryTypes,
                "unexpected number of oplog entry types - when adding a new oplog entry type, "
                "please make sure that the change stream event transformer handles it correctly!");

            throwUnsupportedOplogEntryType(input, /*error=*/"unhandled case");
        }
    }

    // UUID should always be present except for a known set of operation types.
    tassert(7826901,
            str::stream() << "Saw a '" << operationType << "' op without a UUID",
            !requireUUID || !uuid.missing() || kOpsWithoutUUID.contains(operationType));

    // Extract the 'txnOpIndex' field. This will be missing unless we are unwinding a transaction.
    auto txnOpIndex = input[FieldAccessors::kTxnOpIndex];

    // Add some additional fields only relevant to transactions.
    if (!txnOpIndex.missing()) {
        addTransactionIdFieldsIfPresent(input, doc);
    }

    // Generate the resume token. Note that only 'ts' is always guaranteed to be present.
    auto resumeTokenData =
        makeResumeToken(ts, txnOpIndex, uuid, operationType, documentKey, operationDescription);
    setResumeTokenForEvent(resumeTokenData, &doc);

    doc.addField(DocumentSourceChangeStream::kOperationTypeField, Value(operationType));
    doc.addField(DocumentSourceChangeStream::kClusterTimeField, Value(resumeTokenData.clusterTime));

    if (_changeStreamSpec.getShowCommitTimestamp()) {
        // Commit timestamp for CRUD events in prepared transactions and for an endOfTransaction
        // event. It is present on the input only for those events.
        auto commitTimestamp = input[FieldAccessors::kCommitTimestamp];
        if (!commitTimestamp.missing()) {
            doc.addField(DocumentSourceChangeStream::kCommitTimestampField, commitTimestamp);
        }
    }

    // The 'collectionUUID' field is needed whenever the lookup identity involves the event's
    // UUID: the 'namespaceAndUUID' target (the identity check) and the 'uuid' target (the
    // acquisition), plus the existing internal 'matchCollectionUUIDForUpdateLookup' flag, which
    // the shared helper maps to 'namespaceAndUUID'.
    const auto target = change_stream::effectiveUpdateLookupTarget(_changeStreamSpec);
    const bool needsEventUUID = target == UpdateLookupTargetEnum::kNamespaceAndUUID ||
        target == UpdateLookupTargetEnum::kUUID;
    const bool shouldEmitCollectionUUID =
        change_stream::shouldEmitCollectionUUIDForChangeEvent(_changeStreamSpec) ||
        (needsEventUUID && operationType == DocumentSourceChangeStream::kUpdateOpType);
    if (shouldEmitCollectionUUID && !uuid.missing()) {
        doc.addField(DocumentSourceChangeStream::kCollectionUuidField, uuid);
    }

    const auto wallTime = input[FieldAccessors::kWallClockTime];
    checkValueType(wallTime, repl::OplogEntry::kWallClockTimeFieldName, BSONType::date);
    doc.addField(DocumentSourceChangeStream::kWallTimeField, wallTime);

    // Add the post-image, pre-image id, namespace, documentKey and other fields as appropriate.
    if (!fullDocument.missing()) {
        doc.addField(DocumentSourceChangeStream::kFullDocumentField, std::move(fullDocument));
    }

    // Determine whether the preImageId should be included, for eligible operations. Note that we
    // will include preImageId even if the user requested a post-image but no pre-image, because the
    // pre-image is required to compute the post-image.
    if ((_preImageRequested && kPreImageOps.count(operationType)) ||
        (_postImageRequested && kPostImageOps.count(operationType))) {
        // Extract the 'applyOpsIndex' and 'applyOpsTs' fields. These will be missing unless we are
        // unwinding a transaction.
        auto applyOpsIndex = input[FieldAccessors::kApplyOpsIndex];
        auto applyOpsEntryTs = input[FieldAccessors::kApplyOpsEntryTs];

        // Set 'kPreImageIdField' to the 'ChangeStreamPreImageId'. The DSCSAddPreImage stage
        // will use the id in order to fetch the pre-image from the pre-images collection.
        const auto preImageId = ChangeStreamPreImageId(
            uuid.getUuid(),
            applyOpsEntryTs.missing() ? ts.getTimestamp() : applyOpsEntryTs.getTimestamp(),
            applyOpsIndex.missing() ? 0 : applyOpsIndex.getLong());
        doc.addField(DocumentSourceChangeStream::kPreImageIdField, Value(preImageId.toBSON()));
    }

    // If needed, add the 'ns' field to the change stream document, based on the final value of nss.
    if (!kOpsWithoutNs.contains(operationType)) {
        doc.addField(DocumentSourceChangeStream::kNamespaceField, makeChangeStreamNsField(nss));
    }

    // The event may have a documentKey OR an operationDescription, but not both. We already
    // validated this while creating the resume token.
    if (!documentKey.missing()) {
        doc.addField(DocumentSourceChangeStream::kDocumentKeyField, std::move(documentKey));
    }

    // Control events must be emitted with the corresponding 'operationDescription' field,
    // regardless of change stream being opened in 'showExpandedEvents' mode or not.
    if (shouldAddOperationDescriptionField && !operationDescription.missing()) {
        doc.addField(DocumentSourceChangeStream::kOperationDescriptionField,
                     std::move(operationDescription));
    }

    // Note that the update description field might be the 'missing' value, in which case it will
    // not be serialized.
    if (!updateDescription.missing()) {
        auto updateDescriptionFieldName = _changeStreamSpec.getShowRawUpdateDescription()
            ? DocumentSourceChangeStream::kRawUpdateDescriptionField
            : DocumentSourceChangeStream::kUpdateDescriptionField;
        doc.addField(updateDescriptionFieldName, std::move(updateDescription));
    }

    // For a 'modify' event we add the state before modification if appropriate.
    if (!stateBeforeChange.missing()) {
        doc.addField(DocumentSourceChangeStream::kStateBeforeChangeField, stateBeforeChange);
    }

    if (!nsType.empty()) {
        doc.addField(DocumentSourceChangeStream::kNsTypeField, Value(nsType));
    }

    // If migration events should be returned, add a field 'fromMigrate' to the result event if case
    // the 'fromMigrate' field is set for the oplog entry.
    if (_emitFromMigrateField) {
        if (auto value = input.getField(FieldAccessors::kFromMigrate);
            value.getType() == BSONType::boolean && value.getBool()) {
            // 'fromMigrate' is only ever emitted if the oplog entry has 'fromMigrate: true' set.
            doc.addField(DocumentSourceChangeStream::kFromMigrateField, Value{true});
        }
    }

    return doc.freeze();
}

boost::optional<ChangeStreamDefaultEventTransformation::SupportedEventResult>
ChangeStreamDefaultEventTransformation::handleSupportedEvent(const Document& o2Field) const {
    for (auto&& supportedEvent : _supportedEvents) {
        if (auto lookup = o2Field[supportedEvent]; !lookup.missing()) {
            // Known event.
            const bool isBuiltInEvent =
                std::find(kBuiltInNoopEvents.begin(), kBuiltInNoopEvents.end(), supportedEvent) !=
                kBuiltInNoopEvents.end();
            return ChangeStreamDefaultEventTransformation::SupportedEventResult{
                supportedEvent,
                Value{copyDocExceptFields(o2Field, {supportedEvent})},
                isBuiltInEvent};
        }
    }
    return boost::none;
}

ChangeStreamViewDefinitionEventTransformation::ChangeStreamViewDefinitionEventTransformation(
    const boost::intrusive_ptr<ExpressionContext>& expCtx,
    const DocumentSourceChangeStreamSpec& spec)
    : ChangeStreamEventTransformation(expCtx, spec) {}

std::set<std::string> ChangeStreamViewDefinitionEventTransformation::getFieldNameDependencies()
    const {
    return std::set<std::string>{std::string{repl::OplogEntry::kOpTypeFieldName},
                                 std::string{repl::OplogEntry::kTimestampFieldName},
                                 std::string{repl::OplogEntry::kUuidFieldName},
                                 std::string{repl::OplogEntry::kObjectFieldName},
                                 std::string{DocumentSourceChangeStream::kTxnOpIndexField},
                                 std::string{repl::OplogEntry::kWallClockTimeFieldName}};
}

Document ChangeStreamViewDefinitionEventTransformation::applyTransformation(
    const Document& input) const {
    Value ts = input[FieldAccessors::kTimestamp];
    const auto opType = [&]() -> repl::OpTypeEnum {
        try {
            return getOplogOpType(input);
        } catch (const DBException& ex) {
            // If parsing the oplog entry type failed, bail out.
            throwUnsupportedOplogEntryType(input, ex.toString());
        }
    }();

    std::string_view operationType;
    // Used to populate the 'operationDescription' output field and also to build the resumeToken
    // for some events. Note that any change to the 'operationDescription' for existing events can
    // break changestream resumability between different mongod versions and should thus be avoided!
    Value operationDescription;
    // Optional value containing the namespace type for changestream create events. This will be
    // emitted as 'nsType' field.
    Value nsType;

    // For views, we are transforming the DML operation on the system.views
    // collection into a DDL event as follows:
    // - insert into system.views is turned into a create (collection) event.
    // - update in system.views is turned into a (collection) modify event.
    // - delete in system.views is turned into a drop (collection) event.
    Document oField = input[FieldAccessors::kObject].getDocument();

    // The 'o._id' is the full namespace string of the view.
    const auto nss = createNamespaceStringFromOplogEntry(oField["_id"sv].getStringData());

    // Note: we are intentionally *not* handling any configurable events from the 'supportedEvents'
    // change stream parameter for view-type events here. Handling these events makes no sense here,
    // as the view event transformer will only handle CRUD oplog events in the "system.views"
    // namespace and cannot handle any "noop" oplog entries at all.
    switch (opType) {
        case repl::OpTypeEnum::kInsert: {
            operationType = DocumentSourceChangeStream::kCreateOpType;
            Document opDesc = copyDocExceptFields(oField, {"_id"sv});
            operationDescription = Value(opDesc);

            if (_changeStreamSpec.getShowExpandedEvents()) {
                // Populate 'nsType' field with either "view" or "timeseries".
                auto collectionType = determineCollectionType(oField, nss.dbName());
                tassert(
                    8814202,
                    "'operationDescription.type' should always resolve to 'view' or 'timeseries' "
                    "for view creation event",
                    collectionType == CollectionType::kView ||
                        collectionType == CollectionType::kTimeseries);
                nsType = Value(toString(collectionType));
            }
            break;
        }
        case repl::OpTypeEnum::kUpdate: {
            // To be able to generate a 'modify' event, we need the collMod of a view definition to
            // always log the update as replacement.
            tassert(6188601, "Expected replacement update", !oField["_id"sv].missing());

            operationType = DocumentSourceChangeStream::kModifyOpType;
            operationDescription = Value(copyDocExceptFields(oField, {"_id"sv}));
            break;
        }
        case repl::OpTypeEnum::kDelete: {
            operationType = DocumentSourceChangeStream::kDropCollectionOpType;
            break;
        }
        default: {
            // We shouldn't see an op other than insert, update or delete.
            MONGO_UNREACHABLE_TASSERT(6188600);
        }
    }

    auto resumeTokenData = makeResumeToken(ts,
                                           input[DocumentSourceChangeStream::kTxnOpIndexField],
                                           input[repl::OplogEntry::kUuidFieldName],
                                           operationType,
                                           Value(),
                                           operationDescription);

    MutableDocument doc;
    setResumeTokenForEvent(resumeTokenData, &doc);
    doc.addField(DocumentSourceChangeStream::kOperationTypeField, Value(operationType));
    doc.addField(DocumentSourceChangeStream::kClusterTimeField, Value(resumeTokenData.clusterTime));
    doc.addField(DocumentSourceChangeStream::kWallTimeField, input[FieldAccessors::kWallClockTime]);

    doc.addField(DocumentSourceChangeStream::kNamespaceField, makeChangeStreamNsField(nss));
    doc.addField(DocumentSourceChangeStream::kOperationDescriptionField, operationDescription);

    if (!nsType.missing()) {
        doc.addField(DocumentSourceChangeStream::kNsTypeField, nsType);
    }

    return doc.freeze();
}

ChangeStreamEventTransformer::ChangeStreamEventTransformer(
    const boost::intrusive_ptr<ExpressionContext>& expCtx,
    const DocumentSourceChangeStreamSpec& spec)
    : _defaultEventBuilder(std::make_unique<ChangeStreamDefaultEventTransformation>(expCtx, spec)),
      _viewNsEventBuilder(
          std::make_unique<ChangeStreamViewDefinitionEventTransformation>(expCtx, spec)),
      _isSingleCollStream(ChangeStream::getChangeStreamType(expCtx->getNamespaceString()) ==
                          ChangeStreamType::kCollection) {}

ChangeStreamEventTransformation* ChangeStreamEventTransformer::getBuilder(
    const Document& oplog) const {
    // The nss from the entry is only used here determine which type of transformation to use.
    if (!_isSingleCollStream &&
        NamespaceString::resolvesToSystemDotViews(oplog[FieldAccessors::kNss].getStringData())) {
        return _viewNsEventBuilder.get();
    }
    return _defaultEventBuilder.get();
}

}  // namespace mongo
