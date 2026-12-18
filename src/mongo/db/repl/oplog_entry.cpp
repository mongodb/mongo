// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0


#include "mongo/db/repl/oplog_entry.h"

#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/commands/txn_cmds_gen.h"
#include "mongo/db/feature_flag.h"
#include "mongo/db/multitenancy_gen.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/namespace_string_util.h"
#include "mongo/db/repl/container_oplog_entry_gen.h"
#include "mongo/db/repl/replication_consistency_markers.h"
#include "mongo/db/server_options.h"
#include "mongo/db/shard_role/shard_catalog/index_descriptor.h"
#include "mongo/logv2/log.h"
#include "mongo/logv2/redaction.h"
#include "mongo/shell/bench.h"
#include "mongo/util/str.h"
#include "mongo/util/time_support.h"

#include <array>
#include <string_view>

#include <boost/cstdint.hpp>
#include <boost/move/utility_core.hpp>
#include <boost/none.hpp>
#include <boost/optional.hpp>
#include <boost/optional/optional.hpp>
#include <fmt/format.h>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kReplication


namespace mongo {
namespace repl {
using namespace std::literals::string_view_literals;

namespace {

/**
 * Returns a document representing an oplog entry with the given fields.
 */
BSONObj makeOplogEntryDoc(DurableOplogEntryParams p) {
    BSONObjBuilder builder;

    // OperationSessionInfo
    p.sessionInfo.serialize(&builder);

    // DurableReplOperation fields
    builder.append(OplogEntryBase::kOpTypeFieldName, idl::serialize(p.opType));
    if (p.nss.tenantId() && gMultitenancySupport &&
        gFeatureFlagRequireTenantID.isEnabled(
            serverGlobalParams.featureCompatibility.acquireFCVSnapshot())) {
        p.nss.tenantId()->serializeToBSON(OplogEntryBase::kTidFieldName, &builder);
    }
    builder.append(OplogEntryBase::kNssFieldName,
                   NamespaceStringUtil::serialize(p.nss, SerializationContext::stateDefault()));
    if (p.uuid) {
        p.uuid->appendToBuilder(&builder, OplogEntryBase::kUuidFieldName);
    }
    if (p.container) {
        builder.append(OplogEntryBase::kContainerFieldName, p.container.value());
    }
    builder.append(OplogEntryBase::kObjectFieldName, p.oField);
    if (p.o2Field) {
        builder.append(OplogEntryBase::kObject2FieldName, p.o2Field.value());
    }
    if (p.sizeMetadata) {
        std::visit(OverloadedVisitor{[&](const SingleOpSizeMetadata& m) {
                                         builder.append(OplogEntryBase::kSizeMetadataFieldName,
                                                        m.toBSON());
                                     },
                                     [&](const std::vector<MultiOpSizeMetadata>& ms) {
                                         BSONArrayBuilder arr(builder.subarrayStart(
                                             OplogEntryBase::kSizeMetadataFieldName));
                                         for (const auto& m : ms) {
                                             arr.append(m.toBSON());
                                         }
                                     }},
                   p.sizeMetadata.value());
    }
    if (p.isUpsert) {
        invariant(p.o2Field);
        builder.append(OplogEntryBase::kUpsertFieldName, p.isUpsert.value());
    }
    if (p.preImageOpTime) {
        const BSONObj localObject = p.preImageOpTime.value().toBSON();
        builder.append(OplogEntryBase::kPreImageOpTimeFieldName, localObject);
    }
    if (p.postImageOpTime) {
        const BSONObj localObject = p.postImageOpTime.value().toBSON();
        builder.append(OplogEntryBase::kPostImageOpTimeFieldName, localObject);
    }
    if (p.needsRetryImage) {
        builder.append(OplogEntryBase::kNeedsRetryImageFieldName,
                       idl::serialize(p.needsRetryImage.value()));
    }
    if (p.destinedRecipient) {
        builder.append(OplogEntryBase::kDestinedRecipientFieldName,
                       p.destinedRecipient.value().toString());
    }
    if (p.statementIds.size() == 1) {
        builder.append(OplogEntryBase::kStatementIdsFieldName, p.statementIds.front());
    } else if (!p.statementIds.empty()) {
        builder.append(OplogEntryBase::kStatementIdsFieldName, p.statementIds);
    }
    if (p.fromMigrate) {
        builder.append(OplogEntryBase::kFromMigrateFieldName, p.fromMigrate.value());
    }
    if (p.checkExistenceForDiffInsert) {
        builder.append(OplogEntryBase::kCheckExistenceForDiffInsertFieldName,
                       p.checkExistenceForDiffInsert.value());
    }
    if (p.versionContext) {
        builder.append(OplogEntryBase::kVersionContextFieldName, p.versionContext.value().toBSON());
    }

    // OpTimeBase fields
    builder.append(OplogEntryBase::kTimestampFieldName, p.opTime.getTimestamp());
    builder.append(OplogEntryBase::kTermFieldName, p.opTime.getTerm());

    // OplogEntryBase own fields
    builder.append(OplogEntryBase::kVersionFieldName, p.version);
    builder.append(OplogEntryBase::kWallClockTimeFieldName, p.wallClockTime);
    if (p.idField) {
        p.idField->addToBsonObj(&builder, OplogEntryBase::k_idFieldName);
    }
    if (p.prevWriteOpTimeInTransaction) {
        const BSONObj localObject = p.prevWriteOpTimeInTransaction.value().toBSON();
        builder.append(OplogEntryBase::kPrevWriteOpTimeInTransactionFieldName, localObject);
    }

    return builder.obj();
}
}  // namespace

CommandTypeEnum parseCommandType(const BSONObj& objectField) {
    return idl::deserialize<CommandTypeEnum>(objectField.firstElementFieldNameStringData(),
                                             IDLParserContext("commandString"));
}

void ReplOperation::extractPrePostImageForTransaction(boost::optional<ImageBundle>* image) const {
    auto needsRetryImage = getNeedsRetryImage();
    if (!needsRetryImage) {
        return;
    }

    uassert(6054001,
            fmt::format("{} can only store the pre or post image of one findAndModify operation "
                        "for each transaction",
                        NamespaceString::kConfigImagesNamespace.toStringForErrorMsg()),
            !(*image));

    switch (*needsRetryImage) {
        case repl::RetryImageEnum::kPreImage: {
            invariant(!getPreImage().isEmpty());
            *image = ImageBundle{repl::RetryImageEnum::kPreImage, getPreImage(), Timestamp{}};
            break;
        }
        case repl::RetryImageEnum::kPostImage: {
            invariant(!getPostImage().isEmpty());
            *image = ImageBundle{repl::RetryImageEnum::kPostImage, getPostImage(), Timestamp{}};
            break;
        }
        default:
            MONGO_UNREACHABLE;
    }
}

void ReplOperation::setTid(boost::optional<mongo::TenantId> value) & {
    if (value && gMultitenancySupport &&
        gFeatureFlagRequireTenantID.isEnabled(
            serverGlobalParams.featureCompatibility.acquireFCVSnapshot()))
        DurableReplOperation::setTid(value);
}

// Static
ReplOperation MutableOplogEntry::makeInsertOperation(const NamespaceString& nss,
                                                     UUID uuid,
                                                     const BSONObj& docToInsert,
                                                     const BSONObj& docKey) {
    ReplOperation op;
    op.setOpType(OpTypeEnum::kInsert);
    op.setTid(nss.tenantId());
    op.setNss(nss);
    op.setUuid(uuid);
    op.setObject(docToInsert.getOwned());
    op.setObject2(docKey.getOwned());
    return op;
}

ReplOperation MutableOplogEntry::makeUpdateOperation(const NamespaceString nss,
                                                     UUID uuid,
                                                     const BSONObj& update,
                                                     const BSONObj& criteria) {
    ReplOperation op;
    op.setOpType(OpTypeEnum::kUpdate);
    op.setTid(nss.tenantId());
    op.setNss(nss);
    op.setUuid(uuid);
    op.setObject(update.getOwned());
    op.setObject2(criteria.getOwned());
    return op;
}

ReplOperation MutableOplogEntry::makeDeleteOperation(const NamespaceString& nss,
                                                     UUID uuid,
                                                     const BSONObj& docToDelete) {
    ReplOperation op;
    op.setOpType(OpTypeEnum::kDelete);
    op.setTid(nss.tenantId());
    op.setNss(nss);
    op.setUuid(uuid);
    op.setObject(docToDelete.getOwned());
    return op;
}

BSONObj MutableOplogEntry::makeCreateCollObject(const NamespaceString& collectionName,
                                                const CollectionOptions& options,
                                                const BSONObj& idIndex,
                                                boost::optional<bool> recordIdsReplicated) {
    BSONObjBuilder b;
    b.append("create", std::string{collectionName.coll()});
    {
        // Don't store the UUID as part of the options, but instead only at the top level
        CollectionOptions optionsToStore = options;
        optionsToStore.uuid.reset();
        b.appendElements(optionsToStore.toBSON());
    }

    // Include the full _id index spec in the oplog for index versions >= 2.
    if (!idIndex.isEmpty()) {
        auto versionElem = idIndex[IndexDescriptor::kIndexVersionFieldName];
        invariant(versionElem.isNumber());
        if (IndexDescriptor::IndexVersion::kV2 <=
            static_cast<IndexDescriptor::IndexVersion>(versionElem.numberInt())) {
            b.append("idIndex", idIndex);
        }
    }

    if (recordIdsReplicated.has_value()) {
        b.appendBool("recordIdsReplicated", *recordIdsReplicated);
    }

    return b.obj();
}

BSONObj MutableOplogEntry::makeCreateCollObject2(
    const RecordId& catalogId,
    std::string_view ident,
    const boost::optional<std::string_view>& idIndexIdent) {
    BSONObjBuilder b;
    catalogId.serializeToken("catalogId", &b);
    b.append("ident", ident);
    if (idIndexIdent) {
        b.append("idIndexIdent", *idIndexIdent);
    }
    return b.obj();
}

StatusWith<MutableOplogEntry> MutableOplogEntry::parse(const BSONObj& object) {
    const auto tid = OplogEntry::parseTid(object);
    try {
        MutableOplogEntry oplogEntry;
        const auto vts = tid
            ? boost::make_optional(auth::ValidatedTenancyScopeFactory::create(
                  *tid, auth::ValidatedTenancyScopeFactory::TrustedForInnerOpMsgRequestTag{}))
            : boost::none;
        oplogEntry.parseProtected(
            object,
            IDLParserContext("OplogEntryBase", vts, tid, SerializationContext::stateDefault()));
        return oplogEntry;
    } catch (...) {
        return exceptionToStatus();
    }
    MONGO_UNREACHABLE;
}

ReplOperation MutableOplogEntry::toReplOperation() const noexcept {
    return ReplOperation(getDurableReplOperation());
}

void MutableOplogEntry::setTid(boost::optional<mongo::TenantId> value) & {
    // Only set Tid if we have a TenantId value and the server parameter and feature flag are on.
    if (value && gMultitenancySupport &&
        gFeatureFlagRequireTenantID.isEnabled(
            serverGlobalParams.featureCompatibility.acquireFCVSnapshot()))
        getDurableReplOperation().setTid(std::move(value));
}

void MutableOplogEntry::setOpTime(const OpTime& opTime) & {
    setTimestamp(opTime.getTimestamp());
    if (opTime.getTerm() != OpTime::kUninitializedTerm)
        setTerm(opTime.getTerm());
}

OpTime MutableOplogEntry::getOpTime() const {
    long long term = OpTime::kUninitializedTerm;
    if (getTerm()) {
        term = getTerm().value();
    }
    return OpTime(getTimestamp(), term);
}

size_t DurableOplogEntry::getDurableReplOperationSize(const DurableReplOperation& op) {
    const auto& stmtIds = op.getStatementIds();
    return sizeof(op) + (op.getTid() ? op.getTid()->toString().size() : 0) + op.getNss().size() +
        op.getObject().objsize() + (op.getObject2() ? op.getObject2()->objsize() : 0) +
        (sizeof(std::vector<StmtId>) + (sizeof(StmtId) * stmtIds.size()));
}

StatusWith<DurableOplogEntry> DurableOplogEntry::parse(const BSONObj& object) {
    try {
        return DurableOplogEntry(object);
    } catch (...) {
        return exceptionToStatus();
    }
    MONGO_UNREACHABLE;
}

DurableOplogEntry::DurableOplogEntry(BSONObj rawInput) : _raw(std::move(rawInput)) {
    _raw = _raw.getOwned();

    const auto tid = OplogEntry::parseTid(_raw);

    const auto vts = tid
        ? boost::make_optional(auth::ValidatedTenancyScopeFactory::create(
              *tid, auth::ValidatedTenancyScopeFactory::TrustedForInnerOpMsgRequestTag{}))
        : boost::none;
    parseProtected(
        _raw, IDLParserContext("OplogEntryBase", vts, tid, SerializationContext::stateDefault()));

    // Parse command type from 'o' and 'o2' fields.
    if (isCommand()) {
        _commandType = parseCommandType(getObject());
    }

    if (auto opType = getOpType(); isContainerOpType(opType)) {
        uassert(10704701, "container ops must specify a container field", getContainer());

        const BSONObj& o = getObject();
        switch (opType) {
            case OpTypeEnum::kContainerInsert: {
                const auto containerInsertEntryO = ContainerInsertOplogEntryO::parse(
                    o, IDLParserContext("ContainerInsertOplogEntryO"));
                const auto& key = containerInsertEntryO.getKey();
                const auto& maybeVal = containerInsertEntryO.getValue();
                uassert(13064100,
                        "inserts must specify key with type array, bytes, or integer",
                        key.isArrayKey() || key.isBytesKey() || key.isIntKey());
                if (maybeVal && maybeVal->isArrayVal()) {
                    uassert(13174600,
                            "array-valued inserts must specify a single int key or an equivalent "
                            "length array of keys",
                            key.isIntKey() ||
                                (key.isArrayKey() &&
                                 key.getArrayKeySize() == maybeVal->getArrayVal().size()));
                }
            } break;
            case OpTypeEnum::kContainerUpdate: {
                const auto containerUpdateEntryO = ContainerUpdateOplogEntryO::parse(
                    o, IDLParserContext("ContainerUpdateOplogEntryO"));
                const auto& key = containerUpdateEntryO.getKey();
                const auto& val = containerUpdateEntryO.getValue();
                uassert(13174701,
                        "updates must specify key with type array, bytes, or integer",
                        key.isArrayKey() || key.isBytesKey() || key.isIntKey());
                if (val.isArrayVal()) {
                    uassert(13174702,
                            "array-valued updates must specify a single int key or an equivalent "
                            "length array of keys",
                            key.isIntKey() ||
                                (key.isArrayKey() &&
                                 key.getArrayKeySize() == val.getArrayVal().size()));
                }
            } break;
            case OpTypeEnum::kContainerDelete: {
                ContainerDeleteOplogEntryO::parse(o,
                                                  IDLParserContext("ContainerDeleteOplogEntryO"));
                uassert(10704704,
                        str::stream() << "delete should not contain value: " << redact(o),
                        !o["v"]);
            } break;
            default:
                MONGO_UNREACHABLE;
        }
    }
}

DurableOplogEntry::DurableOplogEntry(OpTime opTime,
                                     OpTypeEnum opType,
                                     const NamespaceString& nss,
                                     const boost::optional<UUID>& uuid,
                                     const boost::optional<bool>& fromMigrate,
                                     const boost::optional<bool>& checkExistenceForDiffInsert,
                                     const boost::optional<VersionContext>& versionContext,
                                     int64_t version,
                                     const BSONObj& oField,
                                     const boost::optional<BSONObj>& o2Field,
                                     const OperationSessionInfo& sessionInfo,
                                     const boost::optional<bool>& isUpsert,
                                     const mongo::Date_t& wallClockTime,
                                     const std::vector<StmtId>& statementIds,
                                     const boost::optional<OpTime>& prevWriteOpTimeInTransaction,
                                     const boost::optional<OpTime>& preImageOpTime,
                                     const boost::optional<OpTime>& postImageOpTime,
                                     const boost::optional<ShardId>& destinedRecipient,
                                     const boost::optional<Value>& idField,
                                     const boost::optional<repl::RetryImageEnum>& needsRetryImage)
    : DurableOplogEntry(makeOplogEntryDoc(DurableOplogEntryParams{opTime,
                                                                  opType,
                                                                  nss,
                                                                  /* container */ boost::none,
                                                                  uuid,
                                                                  fromMigrate,
                                                                  checkExistenceForDiffInsert,
                                                                  versionContext,
                                                                  version,
                                                                  oField,
                                                                  o2Field,
                                                                  sessionInfo,
                                                                  /* sizeMetadata */ boost::none,
                                                                  isUpsert,
                                                                  wallClockTime,
                                                                  statementIds,
                                                                  prevWriteOpTimeInTransaction,
                                                                  preImageOpTime,
                                                                  postImageOpTime,
                                                                  destinedRecipient,
                                                                  idField,
                                                                  needsRetryImage})) {}


DurableOplogEntry::DurableOplogEntry(const DurableOplogEntryParams& p)
    : DurableOplogEntry(makeOplogEntryDoc(p)) {}

bool DurableOplogEntry::isCommand() const {
    return getOpType() == OpTypeEnum::kCommand;
}

// static
bool DurableOplogEntry::isCrudOpType(OpTypeEnum opType) {
    switch (opType) {
        case OpTypeEnum::kInsert:
        case OpTypeEnum::kDelete:
        case OpTypeEnum::kUpdate:
            return true;
        case OpTypeEnum::kContainerInsert:
        case OpTypeEnum::kContainerUpdate:
        case OpTypeEnum::kContainerDelete:
        case OpTypeEnum::kCommand:
        case OpTypeEnum::kNoop:
        case OpTypeEnum::kKeyMaterial:
        case OpTypeEnum::kCMKRotation:
            return false;
    }
    MONGO_UNREACHABLE;
}

bool DurableOplogEntry::isCrudOpType() const {
    return isCrudOpType(getOpType());
}

bool DurableOplogEntry::isContainerOpType() const {
    return isContainerOpType(getOpType());
}

bool DurableOplogEntry::isUpdateOrDelete() const {
    auto opType = getOpType();
    switch (opType) {
        case OpTypeEnum::kDelete:
        case OpTypeEnum::kUpdate:
            return true;
        case OpTypeEnum::kInsert:
        case OpTypeEnum::kCommand:
        case OpTypeEnum::kContainerInsert:
        case OpTypeEnum::kContainerUpdate:
        case OpTypeEnum::kContainerDelete:
        case OpTypeEnum::kNoop:
        case OpTypeEnum::kKeyMaterial:
        case OpTypeEnum::kCMKRotation:
            return false;
    }
    MONGO_UNREACHABLE;
}

bool DurableOplogEntry::isContainerOpType(OpTypeEnum opType) {
    return opType == OpTypeEnum::kContainerInsert || opType == OpTypeEnum::kContainerUpdate ||
        opType == OpTypeEnum::kContainerDelete;
}

bool DurableOplogEntry::shouldPrepare() const {
    return getCommandType() == CommandTypeEnum::kApplyOps &&
        getObject()[ApplyOpsCommandInfoBase::kPrepareFieldName].booleanSafe();
}

bool DurableOplogEntry::applyOpsIsLinkedTransactionally() const {
    return static_cast<bool>(getPrevWriteOpTimeInTransaction()) &&
        getMultiOpType().value_or(MultiOplogEntryType::kLegacyMultiOpType) !=
        MultiOplogEntryType::kApplyOpsAppliedSeparately;
}

bool DurableOplogEntry::applyOpsIsMarkedRetryable() const {
    if (getCommandType() != CommandTypeEnum::kApplyOps) {
        return false;
    }
    auto t = getMultiOpType().value_or(MultiOplogEntryType::kLegacyMultiOpType);
    return t == MultiOplogEntryType::kApplyOpsAppliedSeparately ||
        t == MultiOplogEntryType::kApplyOpsAppliedAtomically;
}

bool DurableOplogEntry::isInTransaction() const {
    if (!getTxnNumber() || !getSessionId())
        return false;
    if (getCommandType() == CommandTypeEnum::kAbortTransaction ||
        getCommandType() == CommandTypeEnum::kCommitTransaction)
        return true;
    if (getCommandType() != CommandTypeEnum::kApplyOps)
        return false;
    // Only kLegacyMultiOpType applyOps entries are multi-document transactions. Retryable-write
    // applyOps (kApplyOpsAppliedSeparately, kApplyOpsAppliedAtomically) carry prevOpTime for
    // chain-walking on secondaries but are not transactions.
    return static_cast<bool>(getPrevWriteOpTimeInTransaction()) &&
        getMultiOpType().value_or(MultiOplogEntryType::kLegacyMultiOpType) ==
        MultiOplogEntryType::kLegacyMultiOpType;
}

bool DurableOplogEntry::isSingleOplogEntryTransaction() const {
    if (getCommandType() != CommandTypeEnum::kApplyOps || !getTxnNumber() || !getSessionId() ||
        getObject()[ApplyOpsCommandInfoBase::kPartialTxnFieldName].booleanSafe()) {
        return false;
    }
    auto prevOptimeOpt = getPrevWriteOpTimeInTransaction();
    if (!prevOptimeOpt ||
        getMultiOpType().value_or(MultiOplogEntryType::kLegacyMultiOpType) !=
            MultiOplogEntryType::kLegacyMultiOpType) {
        return false;
    }
    return prevOptimeOpt->isNull();
}

bool DurableOplogEntry::isEndOfLargeTransaction() const {
    if (getCommandType() != CommandTypeEnum::kApplyOps) {
        // If the oplog entry is neither commit nor abort, then it must be an applyOps. Otherwise,
        // it cannot be a terminal oplog entry of a large transaction.
        return false;
    }
    auto prevOptimeOpt = getPrevWriteOpTimeInTransaction();
    if (!prevOptimeOpt) {
        // If there is no prevWriteOptime, then this oplog entry is not a part of a transaction.
        return false;
    }
    // There should be a previous oplog entry in a multiple oplog entry transaction if this is
    // supposed to be the last one. The first oplog entry in a large transaction will have a null
    // ts.  The end of a large transaction should not have a partialTxn field, and only
    // kLegacyMultiOpType entries are multi-document transactions.
    return !prevOptimeOpt->isNull() && !isPartialTransaction() &&
        getMultiOpType().value_or(MultiOplogEntryType::kLegacyMultiOpType) ==
        MultiOplogEntryType::kLegacyMultiOpType;
}

bool DurableOplogEntry::isSingleOplogEntryTransactionWithCommand() const {
    if (!isSingleOplogEntryTransaction()) {
        return false;
    }
    // Since we know that this oplog entry at this point is part of a transaction, we can safely
    // assume that it has an applyOps field.
    auto applyOps = getObject().getField("applyOps");
    // Iterating through the entire applyOps array is not optimal for performance. A potential
    // optimization, if necessary, could be to ensure the primary always constructs applyOps oplog
    // entries with commands at the beginning.
    for (BSONElement e : applyOps.Array()) {
        auto const opType = e.Obj().getStringField(OplogEntry::kOpTypeFieldName);
        if (opType == "c"sv) {
            return true;
        }
    }
    return false;
}

bool DurableOplogEntry::isNewPrimaryNoop() const {
    if (getOpType() == OpTypeEnum::kNoop &&
        getObject().getStringField(kNewPrimaryMsgField) == kNewPrimaryMsg) {
        return true;
    }

    return false;
}

boost::optional<RecordIdsGroupMembership> DurableOplogEntry::getNewPrimaryRecordIdsGroup() const {
    if (!isNewPrimaryNoop()) {
        return boost::none;
    }

    try {
        const auto o =
            NewPrimaryNoopObject::parse(getObject(), IDLParserContext("NewPrimaryNoopObject"));
        const auto& group = o.getRecordIdsGroup();
        if (!group) {
            // A groupless primary announces no group.
            return boost::none;
        }
        return RecordIdsGroupMembership{group->getGroupId(), group->getFoundingOpTime()};
    } catch (const DBException& ex) {
        // A malformed group is not a usable announcement, so treat the primary as groupless.
        LOGV2_WARNING(13977000,
                      "Ignoring malformed Replicated RecordIds group in new-primary no-op",
                      "error"_attr = redact(ex.toStatus()),
                      "opTime"_attr = getOpTime(),
                      "o"_attr = redact(getObject()));
        return boost::none;
    }
}

bool DurableOplogEntry::isIndexCommandType() const {
    return getOpType() == OpTypeEnum::kCommand &&
        ((getCommandType() == CommandTypeEnum::kCreateIndexes) ||
         (getCommandType() == CommandTypeEnum::kStartIndexBuild) ||
         (getCommandType() == CommandTypeEnum::kCommitIndexBuild) ||
         (getCommandType() == CommandTypeEnum::kAbortIndexBuild) ||
         (getCommandType() == CommandTypeEnum::kDropIndexes));
}

BSONElement DurableOplogEntry::getIdElement() const {
    invariant(isCrudOpType());
    if (getOpType() == OpTypeEnum::kUpdate) {
        // We cannot use getObjectContainingDocumentKey() here because the BSONObj will go out
        // of scope after we return the BSONElement.
        fassert(31080, getObject2() != boost::none);
        return getObject2()->getField("_id");
    } else {
        return getObject()["_id"];
    }
}

BSONObj DurableOplogEntry::getOperationToApply() const {
    return getObject();
}

BSONObj DurableOplogEntry::getObjectContainingDocumentKey() const {
    invariant(isCrudOpType());
    if (getOpType() == OpTypeEnum::kUpdate) {
        fassert(31081, getObject2() != boost::none);
        return *getObject2();
    } else {
        return getObject();
    }
}

CommandTypeEnum DurableOplogEntry::getCommandType() const {
    return _commandType;
}

int DurableOplogEntry::getRawObjSizeBytes() const {
    return _raw.objsize();
}

std::string DurableOplogEntry::toString() const {
    return _raw.toString();
}

std::ostream& operator<<(std::ostream& s, const DurableOplogEntry& o) {
    return s << o.toString();
}

std::ostream& operator<<(std::ostream& s, const OplogEntry& o) {
    return s << o.toStringForLogging();
}

std::ostream& operator<<(std::ostream& s, const ReplOperation& o) {
    return s << o.toBSON().toString();
}

OplogEntry::OplogEntry(DurableOplogEntry entry)
    : _entry(std::move(entry)), _needsRetryImage(_entry.getNeedsRetryImage()) {}

OplogEntry::OplogEntry(const BSONObj& entry)
    : OplogEntry(uassertStatusOK(DurableOplogEntry::parse(entry))) {}
void OplogEntry::setEntry(DurableOplogEntry entry) {
    _entry = std::move(entry);
}

bool operator==(const OplogEntry& lhs, const OplogEntry& rhs) {
    if (lhs.isForCappedCollection() != rhs.isForCappedCollection()) {
        return false;
    }

    return lhs.getEntry() == rhs.getEntry();
}

StatusWith<OplogEntry> OplogEntry::parse(const BSONObj& object) {
    auto parseStatus = DurableOplogEntry::parse(object);

    if (!parseStatus.isOK()) {
        return parseStatus;
    }

    return OplogEntry(std::move(parseStatus.getValue()));
}

boost::optional<TenantId> OplogEntry::parseTid(const BSONObj& object) {
    if (!gMultitenancySupport) {
        return boost::none;
    }
    BSONElement tidElem = object["tid"];
    if (tidElem.eoo()) {
        return boost::none;
    }
    return TenantId::parseFromBSON(tidElem);
}

std::string OplogEntry::toStringForLogging() const {
    return toBSONForLogging().toString();
}
BSONObj OplogEntry::toBSONForLogging() const {
    BSONObjBuilder builder;
    auto entry = _entry.toBSON();

    builder.append("oplogEntry", entry);

    if (_isForCappedCollection) {
        builder.append("isForCappedCollection", _isForCappedCollection);
    }
    if (_commitTransactionTimestamp) {
        builder.append(kExtractedCommitTransactionTimestampField, *_commitTransactionTimestamp);
    }

    return builder.obj();
}

bool OplogEntry::isForCappedCollection() const {
    return _isForCappedCollection;
}

void OplogEntry::setIsForCappedCollection(bool isForCappedCollection) {
    _isForCappedCollection = isForCappedCollection;
}

const boost::optional<mongo::Value>& OplogEntry::get_id() const& {
    return _entry.get_id();
}

const std::vector<StmtId>& OplogEntry::getStatementIds() const& {
    return _entry.getStatementIds();
}

const OperationSessionInfo& OplogEntry::getOperationSessionInfo() const {
    return _entry.getOperationSessionInfo();
}
const boost::optional<mongo::LogicalSessionId>& OplogEntry::getSessionId() const {
    return _entry.getSessionId();
}

boost::optional<std::int64_t> OplogEntry::getTxnNumber() const {
    return _entry.getTxnNumber();
}

const DurableReplOperation& OplogEntry::getDurableReplOperation() const {
    return _entry.getDurableReplOperation();
}

mongo::repl::OpTypeEnum OplogEntry::getOpType() const {
    return _entry.getOpType();
}

const boost::optional<mongo::TenantId>& OplogEntry::getTid() const {
    return _entry.getTid();
}

const mongo::NamespaceString& OplogEntry::getNss() const {
    return _entry.getNss();
}

const boost::optional<mongo::UUID>& OplogEntry::getUuid() const {
    return _entry.getUuid();
}

boost::optional<std::string_view> OplogEntry::getContainer() const {
    return _entry.getContainer();
}

const mongo::BSONObj& OplogEntry::getObject() const {
    return _entry.getObject();
}

const boost::optional<mongo::BSONObj>& OplogEntry::getObject2() const {
    return _entry.getObject2();
}

boost::optional<bool> OplogEntry::getIsTimeseries() const {
    return _entry.getIsTimeseries();
}

const boost::optional<OplogEntrySizeMetadata>& OplogEntry::getSizeMetadata() const {
    return _entry.getSizeMetadata();
}

boost::optional<bool> OplogEntry::getUpsert() const {
    return _entry.getUpsert();
}

const boost::optional<mongo::repl::OpTime>& OplogEntry::getPreImageOpTime() const {
    return _entry.getPreImageOpTime();
}

const boost::optional<mongo::ShardId>& OplogEntry::getDestinedRecipient() const {
    return _entry.getDestinedRecipient();
}

const mongo::Timestamp& OplogEntry::getTimestamp() const {
    return _entry.getTimestamp();
}

boost::optional<std::int64_t> OplogEntry::getTerm() const {
    return _entry.getTerm();
}

const mongo::Date_t& OplogEntry::getWallClockTime() const {
    return _entry.getWallClockTime();
}

std::int64_t OplogEntry::getVersion() const {
    return _entry.getVersion();
}

boost::optional<bool> OplogEntry::getFromMigrate() const& {
    return _entry.getFromMigrate();
}

bool OplogEntry::getCheckExistenceForDiffInsert() const& {
    return _entry.getCheckExistenceForDiffInsert().get_value_or(false);
}

const boost::optional<VersionContext>& OplogEntry::getVersionContext() const {
    return _entry.getVersionContext();
}

const boost::optional<mongo::repl::OpTime>& OplogEntry::getPrevWriteOpTimeInTransaction() const& {
    return _entry.getPrevWriteOpTimeInTransaction();
}

const boost::optional<mongo::repl::OpTime>& OplogEntry::getPostImageOpTime() const& {
    return _entry.getPostImageOpTime();
}

boost::optional<mongo::repl::MultiOplogEntryType> OplogEntry::getMultiOpType() const& {
    return _entry.getMultiOpType();
}

boost::optional<RetryImageEnum> OplogEntry::getNeedsRetryImage() const {
    return _needsRetryImage;
}

void OplogEntry::clearNeedsRetryImage() {
    _needsRetryImage = boost::none;
}

OpTime OplogEntry::getOpTime() const {
    return _entry.getOpTime();
}

bool OplogEntry::isCommand() const {
    return _entry.isCommand();
}

bool OplogEntry::applyOpsIsLinkedTransactionally() const {
    return _entry.applyOpsIsLinkedTransactionally();
}

bool OplogEntry::applyOpsIsMarkedRetryable() const {
    return _entry.applyOpsIsMarkedRetryable();
}

bool OplogEntry::isInTransaction() const {
    return _entry.isInTransaction();
}

bool OplogEntry::isPartialTransaction() const {
    return _entry.isPartialTransaction();
}

bool OplogEntry::isEndOfLargeTransaction() const {
    return _entry.isEndOfLargeTransaction();
}

bool OplogEntry::isPreparedCommit() const {
    return _entry.isPreparedCommit();
}

bool OplogEntry::isPreparedAbort() const {
    return _entry.isPreparedAbort();
}

bool OplogEntry::isPreparedCommitOrAbort() const {
    return _entry.isPreparedCommitOrAbort();
}

bool OplogEntry::isPreparedTransactionCommand() const {
    return _entry.isPreparedTransactionCommand();
}

bool OplogEntry::isTerminalApplyOps() const {
    return _entry.isTerminalApplyOps();
}

bool OplogEntry::isSingleOplogEntryTransaction() const {
    return _entry.isSingleOplogEntryTransaction();
}

bool OplogEntry::isSingleOplogEntryTransactionWithCommand() const {
    return _entry.isSingleOplogEntryTransactionWithCommand();
}

bool OplogEntry::isNewPrimaryNoop() const {
    return _entry.isNewPrimaryNoop();
}

boost::optional<RecordIdsGroupMembership> OplogEntry::getNewPrimaryRecordIdsGroup() const {
    return _entry.getNewPrimaryRecordIdsGroup();
}

bool OplogEntry::shouldLogAsDDLOperation() const {
    static constexpr std::array ddlOpsToLog{"create"sv,
                                            "drop"sv,
                                            "renameCollection"sv,
                                            "collMod"sv,
                                            "dropDatabase"sv,
                                            "createIndexes"sv,
                                            "dropIndexes"sv};
    return _entry.isCommand() &&
        std::find(ddlOpsToLog.begin(),
                  ddlOpsToLog.end(),
                  _entry.getObject().firstElementFieldName()) != ddlOpsToLog.end();
}

uint64_t OplogEntry::getApplyOpsIndex() const {
    return _applyOpsIndex;
}

void OplogEntry::setApplyOpsIndex(uint64_t value) {
    _applyOpsIndex = value;
}

const boost::optional<mongo::Timestamp>& OplogEntry::getApplyOpsTimestamp() const {
    return _applyOpsTimestamp;
}

void OplogEntry::setApplyOpsTimestamp(boost::optional<mongo::Timestamp> value) {
    _applyOpsTimestamp = value;
}

const boost::optional<mongo::Date_t>& OplogEntry::getApplyOpsWallClockTime() const {
    return _applyOpsWallClockTime;
}
void OplogEntry::setApplyOpsWallClockTime(boost::optional<mongo::Date_t> value) {
    _applyOpsWallClockTime = value;
}

const boost::optional<mongo::Timestamp>& OplogEntry::getCommitTransactionTimestamp() const {
    return _commitTransactionTimestamp;
}

void OplogEntry::setCommitTransactionTimestamp(boost::optional<mongo::Timestamp> value) {
    _commitTransactionTimestamp = value;
}

StatusWith<Timestamp> OplogEntry::extractCommitTransactionTimestamp() const {
    if (!isInTransaction()) {
        return Status{mongo::ErrorCodes::Error(11730800),
                      str::stream() << "Expected a transaction oplog entry but found "
                                    << redact(toBSONForLogging())};
    }
    if (isTerminalApplyOps()) {
        return getTimestamp();
    }
    if (getCommandType() == repl::OplogEntry::CommandType::kCommitTransaction) {
        auto commitTxnObj = CommitTransactionOplogObject::parse(getObject());
        return *commitTxnObj.getCommitTimestamp();
    }
    return Status{
        mongo::ErrorCodes::Error(11730801),
        str::stream() << "Expected a terminal applyOps oplog entry or a commitTransaction oplog "
                         "entry but found op type "
                      << idl::serialize(getOpType())};
}

mongo::Timestamp OplogEntry::getTimestampForPreImage() const {
    return getApplyOpsTimestamp().get_value_or(getTimestamp());
}

mongo::Date_t OplogEntry::getWallClockTimeForPreImage() const {
    return getApplyOpsWallClockTime().get_value_or(getWallClockTime());
}

bool OplogEntry::isCrudOpType() const {
    return _entry.isCrudOpType();
}

bool OplogEntry::isContainerOpType() const {
    return _entry.isContainerOpType();
}

bool OplogEntry::isUpdateOrDelete() const {
    return _entry.isUpdateOrDelete();
}

bool OplogEntry::isIndexCommandType() const {
    return _entry.isIndexCommandType();
}

bool OplogEntry::shouldPrepare() const {
    return _entry.shouldPrepare();
}

boost::optional<OpTime> OplogEntry::getPrepareStartOpTime() const {
    tassert(14133700, "Expected a prepare oplog entry", shouldPrepare());
    // Like shouldPrepare(), read the field directly instead of parsing the whole applyOps object.
    const auto elem = getObject()[ApplyOpsCommandInfoBase::kStartOpTimeFieldName];
    if (elem.eoo()) {
        return boost::none;
    }
    return OpTime::parse(elem);
}

BSONElement OplogEntry::getIdElement() const {
    return _entry.getIdElement();
}

BSONObj OplogEntry::getOperationToApply() const {
    return _entry.getOperationToApply();
}

BSONObj OplogEntry::getObjectContainingDocumentKey() const {
    return _entry.getObjectContainingDocumentKey();
}

OplogEntry::CommandType OplogEntry::getCommandType() const {
    return _entry.getCommandType();
}

int OplogEntry::getRawObjSizeBytes() const {
    return _entry.getRawObjSizeBytes();
}

const BSONObj& OplogEntry::getRaw() const {
    return _entry.getRaw();
}

OplogEntryParserNonStrict::OplogEntryParserNonStrict(const BSONObj& oplogEntry)
    : _oplogEntryObject{oplogEntry.getOwned()} {}

repl::OpTime OplogEntryParserNonStrict::getOpTime() const {
    return uassertStatusOKWithContext(repl::OpTime::parseFromOplogEntry(_oplogEntryObject),
                                      str::stream() << "Failed to parse opTime");
}

repl::OpTypeEnum OplogEntryParserNonStrict::getOpType() const {
    auto opTypeElement = _oplogEntryObject[repl::OplogEntry::kOpTypeFieldName];
    uassert(8881100,
            str::stream() << "Invalid '" << repl::OplogEntry::kOpTypeFieldName
                          << "' field type (expected String)",
            opTypeElement.type() == BSONType::string);
    return idl::deserialize<repl::OpTypeEnum>(opTypeElement.checkAndGetStringData(),
                                              IDLParserContext("ChangeStreamEntry.op"));
}

BSONObj OplogEntryParserNonStrict::getObject() const {
    auto objectElement = _oplogEntryObject[repl::OplogEntry::kObjectFieldName];
    uassert(8881101,
            str::stream() << "Invalid '" << repl::OplogEntry::kObjectFieldName
                          << "' field type (expected Object)",
            objectElement.isABSONObj());
    return objectElement.Obj();
}

}  // namespace repl
}  // namespace mongo
