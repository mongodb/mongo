// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/base/error_codes.h"
#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsontypes.h"
#include "mongo/bson/timestamp.h"
#include "mongo/db/api_parameters.h"
#include "mongo/db/auth/action_set.h"
#include "mongo/db/auth/action_type.h"
#include "mongo/db/auth/privilege.h"
#include "mongo/db/auth/resource_pattern.h"
#include "mongo/db/exec/document_value/value.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/pipeline/change_stream.h"
#include "mongo/db/pipeline/change_stream_constants.h"
#include "mongo/db/pipeline/document_source.h"
#include "mongo/db/pipeline/document_source_change_stream_gen.h"
#include "mongo/db/pipeline/document_source_match.h"
#include "mongo/db/pipeline/document_source_single_document_transformation.h"
#include "mongo/db/pipeline/expression_context.h"
#include "mongo/db/pipeline/field_path.h"
#include "mongo/db/pipeline/lite_parsed_document_source.h"
#include "mongo/db/pipeline/resume_token.h"
#include "mongo/db/query/query_feature_flags_gen.h"
#include "mongo/db/read_concern_support_result.h"
#include "mongo/db/repl/read_concern_level.h"
#include "mongo/stdx/unordered_set.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/intrusive_counter.h"
#include "mongo/util/modules.h"
#include "mongo/util/str.h"

#include <list>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include <boost/optional/optional.hpp>
#include <boost/smart_ptr/intrusive_ptr.hpp>

namespace mongo {

DECLARE_STAGE_PARAMS_DERIVED_DEFAULT(ChangeStream);

/**
 * The $changeStream stage is an alias for a cursor on oplog followed by a $match stage and a
 * transform stage on mongod.
 */
class [[MONGO_MOD_NEEDS_REPLACEMENT]] DocumentSourceChangeStream final {
public:
    class LiteParsed : public LiteParsedDocumentSourceDefault<LiteParsed> {
    public:
        static std::unique_ptr<LiteParsed> parse(const NamespaceString& nss,
                                                 const BSONElement& spec,
                                                 const LiteParserOptions& options) {
            uassert(6188500,
                    str::stream() << "$changeStream must take a nested object but found: " << spec,
                    spec.type() == BSONType::object);
            return std::make_unique<LiteParsed>(spec, nss);
        }

        LiteParsed(const BSONElement& spec, NamespaceString nss)
            : LiteParsedDocumentSourceDefault(spec), _nss(std::move(nss)) {}

        bool isChangeStream() const final {
            return true;
        }

        stdx::unordered_set<NamespaceString> getInvolvedNamespaces() const final {
            return stdx::unordered_set<NamespaceString>();
        }

        ActionSet actions{ActionType::changeStream, ActionType::find};
        // Note: 'showSystemEvents' does not require additional privileges. Instead, system.js
        // events are filtered out of the stream unless the user may read system.js, see
        // 'DocumentSourceChangeStream::resolveAllCollectionsRegex()'.
        PrivilegeVector requiredPrivileges(bool isMongos,
                                           bool bypassDocumentValidation) const override {
            if (_nss.isAdminDB() && _nss.isCollectionlessAggregateNS()) {
                // Watching a whole cluster.
                return {Privilege(ResourcePattern::forAnyNormalResource(_nss.tenantId()), actions)};
            } else if (_nss.isCollectionlessAggregateNS()) {
                // Watching a whole database.
                return {Privilege(ResourcePattern::forDatabaseName(_nss.dbName()), actions)};
            } else {
                // Watching a single collection. Note if this is in the admin database it will fail
                // at parse time.
                return {Privilege(ResourcePattern::forExactNamespace(_nss), actions)};
            }
        }

        ReadConcernSupportResult supportsReadConcern(repl::ReadConcernLevel level,
                                                     bool isImplicitDefault) const override {
            // Change streams require "majority" readConcern. If the client did not specify an
            // explicit readConcern, change streams will internally upconvert the readConcern to
            // majority (so clients can always send aggregations without readConcern). We therefore
            // do not permit the cluster-wide default to be applied.
            return onlySingleReadConcernSupported(
                kStageName, repl::ReadConcernLevel::kMajorityReadConcern, level, isImplicitDefault);
        }

        std::unique_ptr<StageParams> getStageParams() const override {
            return std::make_unique<ChangeStreamStageParams>(_originalBson);
        }

        void assertSupportsMultiDocumentTransaction() const override {
            transactionNotSupported(kStageName);
        }

        void assertPermittedInAPIVersion(const APIParameters& apiParameters) const final;

    protected:
        const NamespaceString _nss;
    };

    // The name of the field where the document key (_id and shard key, if present) will be found
    // after the transformation.
    static constexpr std::string_view kDocumentKeyField{"documentKey"};

    // The name of the field where the operation description of the non-CRUD operations will be
    // located. This is complementary to the 'documentKey' for CRUD operations.
    // Note that the operation description of an event will be part of the event's resume token.
    // Thus the operation description for an existing event should never be changed, because
    // otherwise the changestream resumability between different versions of MongoDB may be
    // jeopardized.
    static constexpr std::string_view kOperationDescriptionField{"operationDescription"};

    // The name of the field where the pre-image document will be found, if requested and available.
    static constexpr std::string_view kFullDocumentBeforeChangeField{"fullDocumentBeforeChange"};

    // The name of the field where the full document will be found after the transformation. The
    // full document is only present for certain types of operations, such as an insert.
    static constexpr std::string_view kFullDocumentField{"fullDocument"};

    // The name of the field where the pre-image id will be found. Needed for fetching the pre-image
    // from the pre-images collection.
    static constexpr std::string_view kPreImageIdField{"preImageId"};

    // The name of the field where the change identifier will be located after the transformation.
    static constexpr std::string_view kIdField{"_id"};

    // The name of the field where the namespace of the change will be located after the
    // transformation.
    static constexpr std::string_view kNamespaceField{"ns"};

    // Name of the field which stores information about updates. Only applies when OperationType
    // is "update". Note that this field will be omitted if the 'showRawUpdateDescription' option
    // is enabled in the change stream spec.
    static constexpr std::string_view kUpdateDescriptionField{"updateDescription"};

    // Name of the field which stores the raw update description from the oplog about updates.
    // Only applies when OperationType is "update". Note that this field is only present when
    // the 'showRawUpdateDescription' option is enabled in the change stream spec.
    static constexpr std::string_view kRawUpdateDescriptionField{"rawUpdateDescription"};

    // Name of the field which stores information about the state of the collection before a
    // 'modify' (i.e. collMod) operation.
    static constexpr std::string_view kStateBeforeChangeField{"stateBeforeChange"};

    // The name of the subfield of '_id' where the UUID of the namespace will be located after the
    // transformation.
    static constexpr std::string_view kUuidField{"uuid"};

    // This UUID field represents all of:
    // 1. The UUID for a particular resharding operation.
    // 2. The UUID for the temporary collection that exists during a resharding operation.
    // 3. The UUID for a collection being resharded, once a resharding operation has completed.
    static constexpr std::string_view kReshardingUuidField{"reshardingUUID"};

    // The name of the field where the type of the operation will be located after the
    // transformation.
    static constexpr std::string_view kOperationTypeField{"operationType"};

    // The name of the field where the clusterTime of the change will be located after the
    // transformation. The cluster time will be located inside the change identifier, so the full
    // path to the cluster time will be kIdField + "." + kClusterTimeField.
    static constexpr std::string_view kClusterTimeField{"clusterTime"};

    // The name of the field where the commit timestamp of a prepared transaction will be located.
    // Only shown if 'showExpandedEvents' is used.
    static constexpr std::string_view kCommitTimestampField{"commitTimestamp"};

    static constexpr std::string_view kEndOfTransactionScopesField{"endOfTransactionScopes"};

    // The name of the field with the nsType of a changestream create event. Will contain
    // "collection", "view" or "timeseries". Will only be exposed if 'showExpandedEvents' is used.
    static constexpr std::string_view kNsTypeField{"nsType"};

    // The name of both the "migration marker" field in oplog entries and the output field in change
    // events if the change stream is opened with 'showMigrationEvents=true'.
    static constexpr std::string_view kFromMigrateField{"fromMigrate"};

    // The name of this stage.
    static constexpr std::string_view kStageName{"$changeStream"};

    static constexpr std::string_view kTxnNumberField{"txnNumber"};
    static constexpr std::string_view kLsidField{"lsid"};
    static constexpr std::string_view kTxnOpIndexField{"txnOpIndex"};
    static constexpr std::string_view kApplyOpsIndexField{"applyOpsIndex"};
    static constexpr std::string_view kApplyOpsTsField{"applyOpsTs"};
    static constexpr std::string_view kRawOplogUpdateSpecField{"rawOplogUpdateSpec"};

    // The target namespace of a rename operation.
    static constexpr std::string_view kRenameTargetNssField{"to"};

    // Wall time of the corresponding oplog entry.
    static constexpr std::string_view kWallTimeField{"wallTime"};

    // UUID of a collection corresponding to the event (if applicable).
    static constexpr std::string_view kCollectionUuidField{"collectionUUID"};

    //
    // The different types of operations we can use for the operation type.
    //

    // The classic change events.
    static constexpr std::string_view kUpdateOpType{"update"};
    static constexpr std::string_view kDeleteOpType{"delete"};
    static constexpr std::string_view kReplaceOpType{"replace"};
    static constexpr std::string_view kInsertOpType{"insert"};
    static constexpr std::string_view kDropCollectionOpType{"drop"};
    static constexpr std::string_view kRenameCollectionOpType{"rename"};
    static constexpr std::string_view kDropDatabaseOpType{"dropDatabase"};
    static constexpr std::string_view kInvalidateOpType{"invalidate"};

    // The internal change events that are not exposed to the users.
    static constexpr std::string_view kReshardBeginOpType{"reshardBegin"};
    static constexpr std::string_view kReshardBlockingWritesOpType{"reshardBlockingWrites"};
    static constexpr std::string_view kReshardDoneCatchUpOpType{"reshardDoneCatchUp"};

    // Internal control event signalling a change in the placement of a namespace. These events are
    // not exposed to users, and a stream may not be resumed from one of their resume tokens.
    static constexpr std::string_view kNamespacePlacementChangedOpType{"namespacePlacementChanged"};

    // Emitted when showErrorsAsEvents:true and a recoverable per-document error occurs.
    static constexpr std::string_view kErrorOpType{"error"};

    // Field names of the top-level operationType:"error" event and its nested 'error' document.
    static constexpr std::string_view kErrorField{"error"};
    static constexpr std::string_view kErrorSourceField{"source"};
    static constexpr std::string_view kErrorCodeField{"code"};
    static constexpr std::string_view kErrorCodeNameField{"codeName"};
    static constexpr std::string_view kErrorMessageField{"message"};
    // Shard that reported the failure; set only on sharded clusters.
    static constexpr std::string_view kShardIdField{"shardId"};
    // Earliest oplog entry still available where a resume gap was detected.
    static constexpr std::string_view kEarliestOplogTimestampField{"earliestOplogTimestamp"};

    // Throws QueryFeatureNotAllowed if 'spec' opts into 'showErrorsAsEvents' while the feature
    // flag is disabled at the current FCV. Checked where the user's $changeStream is parsed and
    // again on each shard when it parses the forwarded spec: mongos always runs at the latest FCV,
    // so only the shards can enforce the cluster's actual FCV.
    static void assertShowErrorsAsEventsAllowed(
        const boost::intrusive_ptr<ExpressionContext>& expCtx,
        const DocumentSourceChangeStreamSpec& spec);

    // These events are guarded behind the 'showExpandedEvents' flag.
    static constexpr std::string_view kCreateOpType{"create"};
    static constexpr std::string_view kCreateIndexesOpType{"createIndexes"};
    static constexpr std::string_view kDropIndexesOpType{"dropIndexes"};
    static constexpr std::string_view kShardCollectionOpType{"shardCollection"};
    static constexpr std::string_view kMigrateLastChunkFromShardOpType{"migrateLastChunkFromShard"};
    static constexpr std::string_view kRefineCollectionShardKeyOpType{"refineCollectionShardKey"};
    static constexpr std::string_view kReshardCollectionOpType{"reshardCollection"};
    static constexpr std::string_view kModifyOpType{"modify"};
    static constexpr std::string_view kEndOfTransactionOpType{"endOfTransaction"};

    // These events are guarded behind the 'showSystemEvents' flag.
    static constexpr std::string_view kStartIndexBuildOpType{"startIndexBuild"};
    static constexpr std::string_view kAbortIndexBuildOpType{"abortIndexBuild"};

    // Default regex for collections match which prohibits system collections.
    static constexpr std::string_view kRegexAllCollections{R"((?!(\$|system\.)))"};

    // Regex matching all user collections plus collections exposed when 'showSystemEvents' is set.
    // Does not match a collection named $ or a collection with 'system.' in the name.
    // However, it will still match collection names starting with system.buckets or
    // system.resharding, or a collection exactly named system.js or system.views.
    static constexpr std::string_view kRegexAllCollectionsShowSystemEvents{
        R"((?!(\$|system\.(?!(js$|resharding\.|buckets\.|views$)))))"};

    // Same as 'kRegexAllCollectionsShowSystemEvents', but without system.js. Used when the user is
    // not authorized to read the system.js collections covered by the stream.
    static constexpr std::string_view kRegexAllCollectionsShowSystemEventsExceptSystemJs{
        R"((?!(\$|system\.(?!(resharding\.|buckets\.|views$)))))"};

    static constexpr std::string_view kRegexAllDBs{R"(^(?!(admin|config|local)\.)[^.]+)"};
    static constexpr std::string_view kRegexCmdColl{R"(\$cmd$)"};

    /**
     * Helpers for determining which regex to match a change stream against.
     *
     * When 'showSystemEvents' is set, 'resolveAllCollectionsRegex()' only includes system.js if
     * the user is authorized for 'find' and 'changeStream' on every system.js collection covered by
     * the stream. The scope privileges of whole-db and whole-cluster streams do not cover system
     * collections, so without such a grant system.js events are filtered out.
     */
    static std::string_view resolveAllCollectionsRegex(
        const boost::intrusive_ptr<ExpressionContext>& expCtx);

    /**
     * Returns whether the client of 'opCtx' may read the events on every system.js collection
     * covered by a change stream on 'nss'. 'showSystemEvents' exposes system.js, but the privileges
     * required to open a whole-db or whole-cluster stream do not cover system collections, so
     * system.js events are filtered out when this returns false.
     */
    static bool isAuthorizedForSystemJsEvents(OperationContext* opCtx, const NamespaceString& nss);

    static std::string getNsRegexForChangeStream(
        const boost::intrusive_ptr<ExpressionContext>& expCtx);
    static std::string getCollRegexForChangeStream(
        const boost::intrusive_ptr<ExpressionContext>& expCtx);
    static std::string getViewNsRegexForChangeStream(
        const boost::intrusive_ptr<ExpressionContext>& expCtx);
    static std::string getCmdNsRegexForChangeStream(
        const boost::intrusive_ptr<ExpressionContext>& expCtx);

    /**
     * Helper function that creates the BSON for matching changes to a specific namespace.
     * This will always create a 'BSONObj' with an empty field name. The first and only
     * 'BSONElement' in the 'BSONObj' will contain either a BSON String value with the collection
     * name in case the change stream is opened on a single database, or a BSON RegEx if the change
     * stream is opened on the entire cluster. Callers can use 'BSON("ns" <<
     * getViewNsMatchObjForChangeStream(expCtx).firstElement())' to use the return value.
     */
    static BSONObj getNsMatchObjForChangeStream(
        const boost::intrusive_ptr<ExpressionContext>& expCtx);

    /**
     * Helper function that creates the BSON for matching changes to view definitions.
     * This will always create a 'BSONObj' with an empty field name. The first and only
     * 'BSONElement' in the 'BSONObj' will contain either a BSON String value with the collection
     * name in case the change stream is opened on a single database, or a BSON RegEx if the change
     * stream is opened on the entire cluster. Callers can use 'BSON("ns" <<
     * getViewNsMatchObjForChangeStream(expCtx).firstElement())' to use the return value.
     */
    static BSONObj getViewNsMatchObjForChangeStream(
        const boost::intrusive_ptr<ExpressionContext>& expCtx);

    /**
     * Helper function that creates the BSON for matching a specific collection.
     * This will always create a 'BSONObj' with an empty field name. The first and only
     * 'BSONElement' in the 'BSONObj' will contain either a BSON String value with the collection
     * name in case the change stream is opened on a single collection, and a BSON RegEx otherwise.
     * Callers can use 'BSON("ns" << getCollMatchObjForChangeStream(expCtx).firstElement())' to use
     * the return value.
     */
    static BSONObj getCollMatchObjForChangeStream(
        const boost::intrusive_ptr<ExpressionContext>& expCtx);

    /**
     * Helper function that creates the BSON for matching the '$cmd' namespace.
     * This will always create a 'BSONObj' with an empty field name. The first and only
     * 'BSONElement' in the 'BSONObj' will contain either a BSON String value with the database or
     * collection name in case the change stream is opened on a database or a collection, or a BSON
     * RegEx if the change stream is opened on the entire cluster.
     * Callers can use 'BSON("ns" << getCmdNsMatchObjForChangeStream(expCtx).firstElement())' to use
     * the return value.
     */
    static BSONObj getCmdNsMatchObjForChangeStream(
        const boost::intrusive_ptr<ExpressionContext>& expCtx);

    /**
     * Parses a $changeStream stage from 'elem' and produces the $match and transformation
     * stages required.
     */
    static std::list<boost::intrusive_ptr<DocumentSource>> createFromBson(
        BSONElement elem, const boost::intrusive_ptr<ExpressionContext>& expCtx);

    /**
     * Helper used by various change stream stages. Used for asserting that a certain Value of a
     * field has a certain type. Will uassert() if the field does not have the expected type.
     */
    static void checkValueType(Value v, std::string_view fieldName, BSONType expectedType);

    /**
     * Same as 'checkValueType', except it tolerates the field being missing.
     */
    static void checkValueTypeOrMissing(Value v, std::string_view fieldName, BSONType expectedType);

    /**
     * For a change stream with no resume information supplied by the user, returns the clusterTime
     * at which the new stream should begin scanning the oplog.
     */
    static Timestamp getStartTimeForNewStream(
        const boost::intrusive_ptr<ExpressionContext>& expCtx);

private:
    // Determines the change stream reader version (v1 or v2) from the user's change stream request
    // ('spec') parameter. The v2 reader version will only be selected if the feature flag for
    // precise change stream shard-targeting ('featureFlagChangeStreamPreciseShardTargeting') is
    // enabled. In addition, the change stream must have been opened on a collection, and the user
    // must have explicitly selected the v2 version in the request. For all other combinations, the
    // v1 change stream reader version will be selected.
    static ChangeStreamReaderVersionEnum _determineChangeStreamReaderVersion(
        const boost::intrusive_ptr<ExpressionContext>& expCtx,
        Timestamp atClusterTime,
        const DocumentSourceChangeStreamSpec& spec,
        const ChangeStream& changeStream);

    // Helper function which throws if the $changeStream fails any of a series of semantic checks.
    // For instance, whether it is permitted to run given the current FCV, whether the namespace is
    // valid for the options specified in the spec, etc.
    static void assertIsLegalSpecification(const boost::intrusive_ptr<ExpressionContext>& expCtx,
                                           const DocumentSourceChangeStreamSpec& spec);

    // It is illegal to construct a DocumentSourceChangeStream directly, use createFromBson()
    // instead.
    DocumentSourceChangeStream() = default;
};

/**
 * A LiteParse class to be used to register all internal change stream stages. This class will
 * ensure that all the necessary authentication and input validation checks are applied while
 * parsing.
 */
class DocumentSourceChangeStreamLiteParsedInternalBase
    : public DocumentSourceChangeStream::LiteParsed {
protected:
    DocumentSourceChangeStreamLiteParsedInternalBase(const BSONElement& spec, NamespaceString nss)
        : DocumentSourceChangeStream::LiteParsed(spec, std::move(nss)),
          _privileges({Privilege(ResourcePattern::forClusterResource(_nss.tenantId()),
                                 ActionType::internal)}) {}

public:
    PrivilegeVector requiredPrivileges(bool isMongos, bool bypassDocumentValidation) const final {
        return _privileges;
    }

private:
    const PrivilegeVector _privileges;
};

template <typename StageParamsT>
class DocumentSourceChangeStreamLiteParsedInternal final
    : public DocumentSourceChangeStreamLiteParsedInternalBase {
public:
    DocumentSourceChangeStreamLiteParsedInternal(const BSONElement& originalBson,
                                                 NamespaceString nss)
        : DocumentSourceChangeStreamLiteParsedInternalBase(originalBson, std::move(nss)) {}

    static std::unique_ptr<DocumentSourceChangeStreamLiteParsedInternal> parse(
        NamespaceString nss, const BSONElement& spec, const LiteParserOptions& options) {
        return std::make_unique<DocumentSourceChangeStreamLiteParsedInternal>(spec, std::move(nss));
    }

    std::unique_ptr<StageParams> getStageParams() const final {
        return std::make_unique<StageParamsT>(_originalBson);
    }

private:
    std::unique_ptr<LiteParsedDocumentSource> _doClone() const final {
        return std::make_unique<DocumentSourceChangeStreamLiteParsedInternal>(*this);
    }
};

/**
 * A DocumentSource class for all internal change stream stages. This class is useful for
 * shared logic between all of the internal change stream stages. For internally created match
 * stages see 'DocumentSourceInternalChangeStreamMatch'.
 */
class DocumentSourceInternalChangeStreamStage : public DocumentSource {
public:
    DocumentSourceInternalChangeStreamStage(std::string_view stageName,
                                            const boost::intrusive_ptr<ExpressionContext>& expCtx)
        : DocumentSource(stageName, expCtx) {}

    Value serialize(const query_shape::SerializationOptions& opts =
                        query_shape::SerializationOptions{}) const override {
        if (opts.isShapifying()) {
            // Stages made internally by 'DocumentSourceChangeStream' should not be included in
            // the query shape. When shapifying we will serialize only the user specified
            // $changeStream stage.
            return Value();
        }
        return doSerialize(opts);
    }

    virtual Value doSerialize(const query_shape::SerializationOptions& opts) const = 0;

    static const Id& id;

    Id getId() const override {
        return id;
    }
};

}  // namespace mongo
