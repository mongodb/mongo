// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/replicated_fast_count/size_count_checkpoint_validator.h"

#include "mongo/db/repl/apply_ops_command_info.h"
#include "mongo/db/repl/container_oplog_entry_gen.h"
#include "mongo/db/repl/container_oplog_entry_serialization.h"
#include "mongo/db/repl/internode_validation_hash_utils.h"
#include "mongo/db/repl/oplog_entry_gen.h"
#include "mongo/db/repl/repl_server_parameters_gen.h"
#include "mongo/db/replicated_fast_count/repair_replicated_metadata_gen.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_delta_utils.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_metrics.h"
#include "mongo/db/replicated_fast_count/size_count_store.h"
#include "mongo/db/shard_role/lock_manager/d_concurrency.h"
#include "mongo/db/shard_role/lock_manager/exception_util.h"
#include "mongo/db/shard_role/transaction_resources.h"
#include "mongo/db/storage/ident.h"
#include "mongo/db/storage/kv/kv_engine.h"
#include "mongo/db/storage/storage_engine.h"
#include "mongo/idl/idl_parser.h"
#include "mongo/logv2/log.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/timer.h"

#include <algorithm>
#include <span>
#include <string>
#include <utility>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kStorage

namespace mongo::replicated_fast_count {

// Adds one byte to the size of each live collection in the standby's expected checkpoint.
MONGO_FAIL_POINT_DEFINE(skewStandbyCheckpointSize);

// Flips the low bit of the hash of each live collection in the standby's expected checkpoint.
MONGO_FAIL_POINT_DEFINE(skewStandbyCheckpointHash);

namespace {

thread_local std::vector<ValidatorDeltaRecord>* tValidatorBuffer = nullptr;

void report(ReportingStrategy strategy, int code, std::string message) {
    if (strategy == ReportingStrategy::kFassert) {
        fassertFailed(code, {ErrorCodes::InternalError, std::move(message)});
    } else {
        LOGV2_ERROR(
            code, "Replicated metadata checkpoint validation failed", "error"_attr = message);
    }
}

UUID uuidFromContainerKey(const repl::ContainerKey& key) {
    const std::span<const char> keyBytes = key.getBytesKey();
    return UUID::fromCDR(ConstDataRange(keyBytes.data(), keyBytes.data() + keyBytes.size()));
}

CollectionReplicatedMetadata parseCollectionReplicatedMetadata(const repl::ContainerVal& value) {
    const SizeCountStore::Entry storeEntry = SizeCountStore::parseContainerValue(value.data());
    return CollectionReplicatedMetadata{
        .sizeCount = CollectionSizeCount{.size = storeEntry.size, .count = storeEntry.count},
        .hash = storeEntry.hash};
}

// Returns the `ReplicatedMetadataDelta` in `deltas` with the provided `uuid`, if it exists.
// Otherwise, inserts a new `ReplicatedMetadataDelta` into `deltas`.
//
// The inserted `ReplicatedMetadataDelta` is initialized with the hash XOR identity
// `kEmptyCollectionValidationHash` so future hash deltas for this UUID can be combined. If the hash
// was instead set to `boost::none`, future hash deltas for this UUID would be ignored.
ReplicatedMetadataDelta& getOrCreateEntry(ReplicatedMetadataDeltas& deltas, UUID uuid) {
    return deltas
        .try_emplace(std::move(uuid),
                     ReplicatedMetadataDelta{
                         .metadata = {.sizeCount = CollectionSizeCount{.size = 0, .count = 0},
                                      .hash = kEmptyCollectionValidationHash}})
        .first->second;
}

absl::flat_hash_map<UUID, CollectionReplicatedMetadata> scanMetadataStore(OperationContext* opCtx) {
    auto& ru = *shard_role_details::getRecoveryUnit(opCtx);
    return writeConflictRetry(
        opCtx, ru, "scanMetadataStore", NamespaceString::kAdminCommandNamespace, [&] {
            Lock::GlobalLock readLock(opCtx, MODE_IS);
            auto* storageEngine = opCtx->getServiceContext()->getStorageEngine();
            invariant(storageEngine->getEngine()->hasIdent(ru, ident::kFastCountMetadataStore),
                      "Replicated fast count metadata store must exist to adopt a checkpoint");
            const auto recordStore = storageEngine->getEngine()->getRecordStore(
                opCtx,
                NamespaceString::kAdminCommandNamespace,
                ident::kFastCountMetadataStore,
                RecordStore::Options{.keyFormat = KeyFormat::String},
                /*uuid=*/boost::none);

            const auto& containerVariant = recordStore->getContainer();
            massert(13629502,
                    "Expected replicated fast count metadata record store to hold a "
                    "StringKeyedContainer",
                    std::holds_alternative<std::reference_wrapper<StringKeyedContainer>>(
                        containerVariant));
            auto& container =
                std::get<std::reference_wrapper<StringKeyedContainer>>(containerVariant).get();
            auto cursor = container.getCursor(ru);

            absl::flat_hash_map<UUID, CollectionReplicatedMetadata> contents;
            while (auto record = cursor->next()) {
                const auto& [keySpan, valueSpan] = *record;
                const auto uuid = UUID::fromCDR(ConstDataRange(keySpan.data(), keySpan.size()));
                const auto entry = SizeCountStore::parseContainerValue(valueSpan);
                contents[uuid] = CollectionReplicatedMetadata{
                    .sizeCount = CollectionSizeCount{.size = entry.size, .count = entry.count},
                    .hash = entry.hash};
            }
            return contents;
        });
}

/**
 * Adds the provided `delta` to the provided `entry`, accounting for DDL state and hash update
 * modes.
 */
void addDelta(ReplicatedMetadataDelta& entry, const ReplicatedMetadataDelta& delta) {
    entry.metadata = entry.metadata + delta.metadata;
    if (delta.hashUpdateMode == HashUpdateMode::kSet) {
        entry.metadata.hash = delta.metadata.hash;
        entry.hashUpdateMode = HashUpdateMode::kSet;
    }
    switch (delta.state) {
        case DDLState::kNone:
            // `computeExpectedCheckpoint()` uses DDL state to know if an entry should exist in
            // `_baseline`. If a collection is created and written to in the same checkpoint
            // interval, its DDL state should stay `DDLState::kCreated` so that
            // `computeExpectedCheckpoint()` does not expect an entry in `_baseline`. Thus, we do
            // not overwrite pre-existing DDL state with `DDLState::kNone`.
            break;
        case DDLState::kCreated:
            invariant(entry.state != DDLState::kDropped,
                      "Checkpoint validation does not support collection re-creation with the "
                      "same UUID");
            entry.state = DDLState::kCreated;
            break;
        case DDLState::kDropped:
            entry.state = DDLState::kDropped;
            break;
        case DDLState::kDroppedAndRecreated:
            // TODO(SERVER-137910): After shard migration is enabled, a delta can have DDL state
            // `kDroppedAndRecreated`.
            MONGO_UNREACHABLE;
    }
}
void refreshIntervalGauges(const std::deque<ValidatorInterval>& intervals) {
    const int64_t lagSecs = intervals.size() < 2
        ? 0
        : int64_t(intervals.back().cutoff.getSecs()) - int64_t(intervals.front().cutoff.getSecs());
    setValidationPendingIntervals(intervals.size());
    setValidationIntervalLagSecs(lagSecs);
}

}  // namespace

void validateCheckpoint(const CheckpointContents& standby,
                        const CheckpointContents& primary,
                        ReportingStrategy reportingStrategy) {
    bool failed = false;
    auto reportFailure = [&](int code, std::string message) {
        failed = true;
        report(reportingStrategy, code, std::move(message));
    };
    int64_t entriesValidated = 0;
    int64_t hashesValidated = 0;
    for (const auto& [uuid, metadata] : primary) {
        entriesValidated++;
        if (metadata.has_value() && metadata->hash.has_value()) {
            hashesValidated++;
        }

        // Check each entry in `primary` exists in `standby`, i.e., `primary` ⊆ `standby`.
        const auto standbyIt = standby.find(uuid);
        if (standbyIt == standby.end()) {
            if (metadata.has_value()) {
                reportFailure(13626001,
                              fmt::format("Replicated metadata checkpoint contains a write for "
                                          "collection "
                                          "{} which the standby observed no changes for",
                                          uuid.toString()));
            } else {
                reportFailure(
                    13626002,
                    fmt::format("Replicated metadata checkpoint is missing collection {} which the "
                                "standby did not observe as dropped",
                                uuid.toString()));
            }
            continue;
        }

        // Check that the collection was dropped in both maps or neither map, i.e., `primaryRemoved`
        // == `standbyRemoved`.
        const bool primaryRemoved = !metadata.has_value();
        const bool standbyRemoved = !standbyIt->second.has_value();
        if (primaryRemoved && !standbyRemoved) {
            reportFailure(13626003,
                          fmt::format("Replicated metadata checkpoint drops collection {} "
                                      "which the standby did not observe as dropped",
                                      uuid.toString()));
        } else if (!primaryRemoved && standbyRemoved) {
            reportFailure(
                13626004,
                fmt::format("Replicated metadata checkpoint writes collection {} which the "
                            "standby observed as dropped",
                            uuid.toString()));
        } else if (!primaryRemoved && !standbyRemoved) {
            // Check that the metadata match if neither collection was dropped.
            if (*standbyIt->second != *metadata) {
                reportFailure(
                    13626005,
                    fmt::format("Replicated metadata checkpoint mismatch for collection {}: "
                                "standby {{{}}}, primary checkpoint has {{{}}}",
                                uuid.toString(),
                                standbyIt->second->toString(),
                                metadata->toString()));
            }
        }
    }

    incrementEntriesValidatedCount(entriesValidated);
    incrementHashesValidatedCount(hashesValidated);

    // `primary` ⊆ `standby` ∧ |`standby`| == |`primary`| ⇒ `standby` == `primary`. This early
    // return is an optimization. If the sizes are not equal, we will discover the missing
    // entry or entries below.
    if (standby.size() == primary.size() && reportingStrategy == ReportingStrategy::kFassert) {
        incrementValidatorSuccessCount();
        return;
    }

    // Check each entry in `standby` exists in `primary`, i.e., `standby` ⊆ `primary`.
    for (const auto& [uuid, metadata] : standby) {
        if (!primary.contains(uuid)) {
            reportFailure(13626006,
                          fmt::format("Replicated metadata checkpoint is missing a write for "
                                      "collection "
                                      "{} which the standby observed changed (state: {})",
                                      uuid.toString(),
                                      metadata ? "active" : "dropped"));
        }
    }

    if (failed) {
        incrementValidatorFailureCount();
    } else {
        incrementValidatorSuccessCount();
    }
}

boost::optional<ParsedCheckpoint> tryParseCheckpoint(const repl::OplogEntry& entry) {
    if (entry.getOpType() != repl::OpTypeEnum::kCommand ||
        entry.getCommandType() != repl::CommandTypeEnum::kApplyOps) {
        return boost::none;
    }

    const repl::ApplyOpsCommandInfo applyOpsInfo =
        repl::ApplyOpsCommandInfo::parse(entry.getObject());
    const std::vector<BSONObj>& ops = applyOpsInfo.getOperations();

    CheckpointContents contents;
    boost::optional<Timestamp> validAsOf;
    for (const BSONObj& op : ops) {
        const repl::DurableReplOperation innerOp = repl::DurableReplOperation::parse(op);
        if (!innerOp.getContainer()) {
            tassert(
                13722400,
                "Replicated metadata checkpoint applyOps entry contains a non-container operation",
                contents.empty() && !validAsOf.has_value());
            return boost::none;
        }

        const bool isTimestampStore =
            *innerOp.getContainer() == ident::kFastCountMetadataStoreTimestamps;
        if (!isTimestampStore && *innerOp.getContainer() != ident::kFastCountMetadataStore) {
            tassert(13773602,
                    "Replicated metadata checkpoint applyOps entry contains an unrelated container "
                    "operation",
                    contents.empty() && !validAsOf.has_value());
            return boost::none;
        }

        if (isTimestampStore) {
            tassert(13647901,
                    "No container deletes are applied to the timestamp container",
                    innerOp.getOpType() != repl::OpTypeEnum::kContainerDelete);
        }

        repl::ContainerKey key;
        repl::ContainerVal value;
        switch (innerOp.getOpType()) {
            case repl::OpTypeEnum::kContainerDelete: {
                const repl::ContainerDeleteOplogEntryO parsed =
                    repl::ContainerDeleteOplogEntryO::parse(
                        innerOp.getObject(), IDLParserContext("FastCountCheckpointInnerDelete"));
                contents[uuidFromContainerKey(parsed.getKey())] = boost::none;
                continue;
            }
            case repl::OpTypeEnum::kContainerInsert: {
                const repl::ContainerInsertOplogEntryO parsed =
                    repl::ContainerInsertOplogEntryO::parse(
                        innerOp.getObject(), IDLParserContext("FastCountCheckpointInnerInsert"));
                massert(13647900,
                        fmt::format("Replicated metadata checkpoint {} store container insert is "
                                    "missing a value",
                                    isTimestampStore ? "timestamp" : "metadata"),
                        parsed.getValue().has_value());
                key = parsed.getKey();
                value = *parsed.getValue();
                break;
            }
            case repl::OpTypeEnum::kContainerUpdate: {
                const repl::ContainerUpdateOplogEntryO parsed =
                    repl::ContainerUpdateOplogEntryO::parse(
                        innerOp.getObject(), IDLParserContext("FastCountCheckpointInnerUpdate"));
                key = parsed.getKey();
                value = parsed.getValue();
                break;
            }
            default:
                MONGO_UNREACHABLE;
        }

        if (isTimestampStore) {
            tassert(13773600,
                    "Checkpoint contains multiple fast count timestamp store writes",
                    !validAsOf.has_value());
            const BSONObj valueBson(value.data());
            const BSONElement timestamp = valueBson[kValidAsOfKey];
            tassert(13773601,
                    "Fast count timestamp store write is missing a valid-as-of timestamp",
                    timestamp.type() == BSONType::timestamp);
            validAsOf = timestamp.timestamp();
        } else {
            contents[uuidFromContainerKey(key)] = parseCollectionReplicatedMetadata(value);
        }
    }

    // Check that the checkpoint contains at least one container write to both the metadata
    // store and the timestamps store. The checkpoint (one metadata store write per updated
    // collection and one timestamp store write) may be split across multiple applyOps entries if
    // the size of the entry exceeds maxSizeOfBatchedOperationsInSingleOplogEntryBytes (default
    // 16MB) OR if maxNumberOfBatchedOperationsInSingleOplogEntry is set to a value <  the # of
    // metadata store writes + 1 (the timestamp store write).
    // TODO(SERVER-136501): Validate checkpoints with applyOps entries exceeding 16MB.
    if (contents.empty() || !validAsOf.has_value()) {
        return boost::none;
    }

    return ParsedCheckpoint{
        .checkpoint = std::move(contents), .validAsOf = *validAsOf, .ts = entry.getTimestamp()};
}

void SizeCountCheckpointValidator::preprocessOplogEntry(const repl::OplogEntry& entry) {
    if (entry.getOpType() == repl::OpTypeEnum::kNoop) {
        if (entry.getObject().getStringField("msg") == kWatermarkMsg) {
            recordWatermark(entry.getOpTime().getTimestamp());
        } else if (const auto& o2 = entry.getObject2();
                   o2.has_value() && isRepairReplicatedMetadataO2(*o2)) {
            // `repairReplicatedMetadata` oplog entries with `hSet` present must be serialized with
            // respect to other replicated metadata deltas, so we record all repair entries here,
            // during preprocessing.
            recordRepairDelta(*o2, entry.getOpTime().getTimestamp());
        }
        return;
    }
    boost::optional<ParsedCheckpoint> checkpoint = tryParseCheckpoint(entry);
    if (checkpoint.has_value()) {
        recordCheckpoint(std::move(*checkpoint));
    }
}

void SizeCountCheckpointValidator::recordWatermark(Timestamp watermarkTs) {
    std::lock_guard lk(_mutex);
    // Watermark timestamps are monotonically increasing, so `watermarkTs` should be the largest
    // timestamp seen so far. This also guarantees the queue is sorted.
    invariant(_intervals.empty() || watermarkTs > _intervals.back().cutoff,
              fmt::format("Watermark timestamps should be monotonically increasing; "
                          "watermarkTs={}, cutoff={}",
                          watermarkTs,
                          _intervals.back().cutoff));
    _intervals.push_back(ValidatorInterval{.cutoff = watermarkTs, .data = std::move(_ongoing)});
    _ongoing = {};
    incrementWatermarksRecordedCount();
    refreshIntervalGauges(_intervals);
}

void SizeCountCheckpointValidator::recordCheckpoint(ParsedCheckpoint checkpoint) {
    std::lock_guard lk(_mutex);
    _checkpoints.push_back(std::move(checkpoint));
}

void SizeCountCheckpointValidator::recordRepairDelta(const BSONObj& o2, Timestamp ts) {
    RepairReplicatedMetadataO2 parsed;
    try {
        parsed = RepairReplicatedMetadataO2::parse(o2);
    } catch (const DBException&) {
        return;
    }

    const auto& m = parsed.getM();
    // If `hDiff` and `hSet` are present simultaneously, the primary ignores the oplog entry, so we
    // ignore the entry here too.
    if (m.getHDiff() && m.getHSet()) {
        return;
    }
    if (!m.getSz() && !m.getCt() && !m.getHDiff() && !m.getHSet()) {
        return;
    }

    boost::optional<int64_t> hash;
    HashUpdateMode hashUpdateMode = HashUpdateMode::kFold;
    if (m.getHSet()) {
        hash = m.getHSet();
        hashUpdateMode = HashUpdateMode::kSet;
    } else {
        hash = m.getHDiff() ? m.getHDiff() : kEmptyCollectionValidationHash;
    }

    ReplicatedMetadataDelta delta{
        .metadata = {.sizeCount = CollectionSizeCount{.size = m.getSz().value_or(0),
                                                      .count = m.getCt().value_or(0)},
                     .hash = hash},
        .state = DDLState::kNone,
        .hashUpdateMode = hashUpdateMode};

    const UUID uuid = parsed.getUuid();
    std::lock_guard lk(_mutex);
    auto intervalIt =
        std::find_if(_intervals.begin(), _intervals.end(), [&](const ValidatorInterval& interval) {
            return interval.cutoff >= ts;
        });
    ValidatorIntervalData& dest = intervalIt != _intervals.end() ? intervalIt->data : _ongoing;
    // The oplog applier can apply writes to different documents in the same collection in any
    // order. These writes contribute deltas to collection-level replicated metadata, but we can
    // usually combine these deltas in any order because of the commutative property of addition and
    // XOR. However, the `repairReplicatedMetadata` oplog entry with `hSet` present is a special
    // case because assignment is not commutative. We must assign our expected hash to the new hash
    // before combining any subsequent hashes, and adding a delta to `dest` before the batch is
    // applied ensures this. We also insert non-`hSet` deltas here for simplicity, though we could
    // record them during regular oplog application.
    addDelta(getOrCreateEntry(dest.deltas, uuid), std::move(delta));

    if (m.getHSet()) {
        // If there are multiple `hSet` commands for the same UUID in the same interval, we only
        // record the latest timestamp because the previous hashes get overwritten anyway.
        dest.repairHashSetTimestamps[uuid] = ts;
    }
}

void SizeCountCheckpointValidator::recordDelta(UUID uuid,
                                               Timestamp ts,
                                               ReplicatedMetadataDelta delta) {
    if (!tValidatorBuffer) {
        return;
    }
    tValidatorBuffer->push_back(
        ValidatorDeltaRecord{.ts = ts, .uuid = uuid, .delta = std::move(delta)});
}

SizeCountCheckpointValidator::ScopedThreadBuffer::ScopedThreadBuffer(
    std::vector<ValidatorDeltaRecord>* buffer) {
    tValidatorBuffer = buffer;
}

SizeCountCheckpointValidator::ScopedThreadBuffer::~ScopedThreadBuffer() {
    tValidatorBuffer = nullptr;
}

void SizeCountCheckpointValidator::mergeAndValidate(OperationContext* opCtx,
                                                    const ValidatorBuffers& threadRecords,
                                                    UUID oplogUuid,
                                                    Timestamp lastAppliedTs) {
    Timer timer;
    std::lock_guard lk(_mutex);
    merge(threadRecords);

    if (!_baseline.has_value()) {
        adoptCheckpoint(opCtx, lastAppliedTs);
        recordValidatorCall(Milliseconds(timer.millis()));
        return;
    }

    size_t validated = 0;
    for (ParsedCheckpoint& parsedCheckpoint : _checkpoints) {
        const Timestamp validAsOf = parsedCheckpoint.validAsOf;
        if (lastAppliedTs < validAsOf) {
            break;
        }

        // Find the interval with the checkpoint's validAsOf timestamp.
        auto intervalIt = std::find_if(
            _intervals.begin(), _intervals.end(), [&](const ValidatorInterval& interval) {
                return interval.cutoff == validAsOf;
            });
        invariant(intervalIt != _intervals.end(),
                  fmt::format("Replicated metadata checkpoint's validAsOf timestamp {} does not "
                              "match any recorded watermark after the baseline was initialized",
                              validAsOf));

        const CheckpointContents standby = computeExpectedCheckpoint(validAsOf, oplogUuid);
        CheckpointContents& primary = parsedCheckpoint.checkpoint;
        // The primary's checkpoint includes replicated metadata for the oplog, but the standby's
        // checkpoint does not. This is because the primary _derives_ oplog replicated metadata
        // while tailing the oplog; the oplog's replicated metadata is not explicitly replicated
        // through the m (metadata) field. Remove the entry from primary's checkpoint so we do not
        // validate it.
        primary.erase(oplogUuid);

        // Skip fasserting on mismatches while still on the initial storage checkpoint so a
        // restarting node does not crash-loop replaying pre-restart divergence.
        if (repl::fassertOnPerCollectionContinuousInternodeValidationFailure.load() &&
            !repl::isOnFirstStorageCheckpoint(opCtx)) {
            validateCheckpoint(standby, primary, ReportingStrategy::kFassert);
        } else {
            validateCheckpoint(standby, primary, ReportingStrategy::kLogError);
        }

        // After validating the checkpoint, we consider all intervals with cutoff <= validAsOf
        // validated. This includes intervals/watermarks that do not have an associated checkpoint.
        // TODO(SERVER-135085): This loop would go away if there existed one watermark per
        // checkpoint. We would simply erase the interval once.
        while (!_intervals.empty() && _intervals.front().cutoff <= validAsOf) {
            _intervals.pop_front();
            incrementWatermarksEvictedCount(1);
        }
        refreshIntervalGauges(_intervals);

        LOGV2(13380115,
              "Checkpoint validator validated checkpoint",
              "validAsOf"_attr = validAsOf,
              "validatedCollections"_attr = standby.size());
        ++validated;
    }

    _checkpoints.erase(_checkpoints.begin(), _checkpoints.begin() + validated);
    recordValidatorCall(Milliseconds(timer.millis()));
}

void SizeCountCheckpointValidator::reset() {
    std::lock_guard lk(_mutex);
    LOGV2(13840300, "Checkpoint validator state reset");
    incrementWatermarksEvictedCount(_intervals.size());
    _baseline.reset();
    _intervals.clear();
    _ongoing = {};
    _checkpoints.clear();
    refreshIntervalGauges(_intervals);
}

bool SizeCountCheckpointValidator::hasBaseline() const {
    std::lock_guard lk(_mutex);
    return _baseline.has_value();
}

bool SizeCountCheckpointValidator::hasPendingCheckpointThrough(Timestamp batchEnd) const {
    std::lock_guard lk(_mutex);
    return !_checkpoints.empty() && _checkpoints.front().ts <= batchEnd;
}

void SizeCountCheckpointValidator::merge(const ValidatorBuffers& threadRecords) {
    for (const auto& records : threadRecords) {
        for (const auto& rec : records) {
            // Find the first interval with cutoff >= ts. After folding, each interval contains the
            // replicated metadata deltas between the previous interval cutoff (exclusive) and its
            // own cutoff (inclusive).
            auto it = std::find_if(
                _intervals.begin(), _intervals.end(), [&](const ValidatorInterval& interval) {
                    return interval.cutoff >= rec.ts;
                });
            if (it != _intervals.end()) {
                invariant(
                    it->cutoff != rec.ts,
                    "Timestamp of a replicated metadata delta should never equal the timestamp "
                    "of a watermark");
            }

            ValidatorIntervalData& dest = it != _intervals.end() ? it->data : _ongoing;
            const auto hashSetIt = dest.repairHashSetTimestamps.find(rec.uuid);
            ReplicatedMetadataDelta delta = rec.delta;
            if (hashSetIt != dest.repairHashSetTimestamps.end() && rec.ts < hashSetIt->second) {
                // Ignore hashes that precede the `repairReplicatedMetadata` oplog entry with `hSet`
                // present.
                delta.metadata.hash = kEmptyCollectionValidationHash;
            }
            addDelta(getOrCreateEntry(dest.deltas, rec.uuid), delta);
        }
    }
}

void SizeCountCheckpointValidator::adoptCheckpoint(OperationContext* opCtx,
                                                   Timestamp lastAppliedTs) {
    if (_checkpoints.empty()) {
        return;
    }

    // Adopt the latest checkpoint whose metadata writes have finished applying.
    const auto readyEnd = std::find_if(_checkpoints.begin(),
                                       _checkpoints.end(),
                                       [&](const auto& entry) { return entry.ts > lastAppliedTs; });
    if (readyEnd == _checkpoints.begin()) {
        return;
    }
    const auto& latestCheckpoint = *std::prev(readyEnd);
    const Timestamp validAsOf = latestCheckpoint.validAsOf;

    // To adopt a checkpoint, we must see its corresponding watermark first. Assume, for the sake of
    // contradiction, that we can adopt a checkpoint without seeing its watermark. Then, given the
    // following oplog with a watermark at timestamp T and a fault at timestamp T':
    //
    // ...--[W]----[deltas]----X---------[ckpt]---...
    //    ts = T            ts = T'   validAsOf = T
    //
    // When the standby restarts, starts applying oplog at T', and adopts ckpt with validAsOf T, it
    // misses all deltas ∈ (T, T'), and subsequent validation is unsound.
    //
    // If we instead only adopt a checkpoint after seeing its watermark at timestamp T, then we must
    // have recorded all deltas after T, and validation is sound.
    //
    // ...---X----[W]----[deltas]----[ckpt]---...
    //          ts = T            validAsOf = T
    //
    const bool watermarkExistsForValidAsOf =
        std::any_of(_intervals.begin(), _intervals.end(), [&](const ValidatorInterval& interval) {
            return interval.cutoff == validAsOf;
        });
    if (watermarkExistsForValidAsOf) {
        // `adoptCheckpoint()` runs after the batch has been applied, so the latest checkpoint's
        // container writes are already persisted in the metadata store. To initialize `_baseline`,
        // we scan the metadata store and adopt its contents without performing validation. From
        // this point on, we can validate all checkpoints by combining `_baseline` with new deltas.
        _baseline = scanMetadataStore(opCtx);
        while (!_intervals.empty() && _intervals.front().cutoff <= validAsOf) {
            _intervals.pop_front();
            incrementWatermarksEvictedCount(1);
        }
        refreshIntervalGauges(_intervals);
        LOGV2(13629501, "Checkpoint validator adopted checkpoint", "validAsOf"_attr = validAsOf);
    }

    const auto skipped = std::distance(_checkpoints.begin(), readyEnd);
    incrementCheckpointsSkippedCount(skipped);
    LOGV2(13629500,
          "Checkpoint validator processed checkpoints without performing validation",
          "checkpointsSkipped"_attr = skipped);

    _checkpoints.erase(_checkpoints.begin(), readyEnd);
}

CheckpointContents SizeCountCheckpointValidator::computeExpectedCheckpoint(Timestamp validAsOf,
                                                                           UUID oplogUuid) {
    invariant(_baseline.has_value(),
              "Expected checkpoint computation requires an initialized baseline");

    // Compute the sum of intervals with cutoff <= validAsOf timestamp.
    ReplicatedMetadataDeltas observed;
    auto it = _intervals.begin();
    while (it != _intervals.end() && it->cutoff <= validAsOf) {
        for (const auto& [uuid, delta] : it->data.deltas) {
            addDelta(getOrCreateEntry(observed, uuid), delta);
        }
        ++it;
    }
    invariant(it != _intervals.begin() && std::prev(it)->cutoff == validAsOf,
              "Expected checkpoint must end on the interval whose cutoff equals the checkpoint's "
              "validAsOf timestamp");

    // Combine the observed deltas with the baseline, advancing the baseline to reflect the
    // validated window. The baseline may contain entries that have not changed since the last
    // checkpoint, so `expected` only contains UUIDs in `observed`.
    CheckpointContents expected;
    for (const auto& [uuid, delta] : observed) {
        if (delta.state == DDLState::kDropped) {
            // If `_baseline` contains an entry for this UUID, it must have been created in another
            // checkpoint, so we expect a `boost::none` entry in the checkpoint.
            if (_baseline->contains(uuid)) {
                expected.emplace(uuid, boost::none);
            }
            // Otherwise, it might have been created and dropped within the same checkpoint, in
            // which case the entry would be absent from the primary's checkpoint. We do not add it
            // to `expected`.
            // TODO(SERVER-138264): Differentiate between a create and drop in one checkpoint vs. a
            // drop without a create.
            _baseline->erase(uuid);
            continue;
        }
        const CollectionReplicatedMetadata base = [&]() -> CollectionReplicatedMetadata {
            if (delta.state == DDLState::kCreated) {
                return CollectionReplicatedMetadata{.sizeCount =
                                                        CollectionSizeCount{.size = 0, .count = 0},
                                                    .hash = kEmptyCollectionValidationHash};
            }
            auto baseIt = _baseline->find(uuid);
            // TODO(SERVER-138205): Invariant that the UUID exists in the baseline once the
            // baseline is seeded with the primary's first checkpoint.
            return baseIt == _baseline->end()
                ? CollectionReplicatedMetadata{.sizeCount =
                                                   CollectionSizeCount{.size = 0, .count = 0},
                                               .hash = kEmptyCollectionValidationHash}
                : baseIt->second;
        }();
        CollectionReplicatedMetadata absolute = base + delta.metadata;
        if (delta.hashUpdateMode == HashUpdateMode::kSet) {
            absolute.hash = delta.metadata.hash;
        }
        expected[uuid] = absolute;
        (*_baseline)[uuid] = absolute;
    }

    if (MONGO_unlikely(skewStandbyCheckpointHash.shouldFail())) {
        for (auto&& [uuid, metadata] : expected) {
            if (metadata && metadata->hash) {
                *metadata->hash ^= 1;
            }
        }
    }

    if (MONGO_unlikely(skewStandbyCheckpointSize.shouldFail())) {
        for (auto&& [uuid, metadata] : expected) {
            if (metadata) {
                metadata->sizeCount.size += 1;
            }
        }
    }

    // The expected checkpoint can include the oplog UUID if the oplog's size/count was repaired. We
    // don't want to validate oplog replicated metadata, so we remove its entry here.
    expected.erase(oplogUuid);

    return expected;
}

}  // namespace mongo::replicated_fast_count
