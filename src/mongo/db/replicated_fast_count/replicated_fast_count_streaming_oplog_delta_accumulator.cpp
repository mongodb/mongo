// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/replicated_fast_count/replicated_fast_count_streaming_oplog_delta_accumulator.h"

#include "mongo/db/commands.h"
#include "mongo/db/namespace_string_util.h"
#include "mongo/db/record_id_helpers.h"
#include "mongo/db/repl/apply_ops_command_info.h"
#include "mongo/db/replicated_fast_count/durable_size_metadata_gen.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_delta_utils.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_metrics.h"
#include "mongo/db/storage/ident.h"
#include "mongo/logv2/log.h"
#include "mongo/util/assert_util.h"

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kDefault

namespace mongo::replicated_fast_count {
namespace {
using namespace std::literals::string_view_literals;

// ---------- Layer 1 / Layer 2 fast-scan support ----------
//
// The cursor scan spends most of its time on entries that will produce no delta (noops, container
// ops, unrelated commands, direct writes to the fast-count store) or that contribute a single
// CRUD delta and nothing else. For both shapes we can decide the outcome from a small subset of
// top-level BSON fields without invoking the full IDL parser.
//
// Layer 1 catches "no delta possible" entries from raw BSON: noop / km / container ops and
// commands whose `o.firstElement` isn't in the set we dispatch on. Direct CRUD on a fast-count-
// store namespace lands here too. A noop whose o2 identifies a repairReplicatedMetadata entry is
// routed to Layer 2 instead, since it carries explicit metadata diff.
//
// Layer 2 handles single-op CRUD (`i`/`u`/`d`) on user collections that carry an `m` size-
// metadata object, and repairReplicatedMetadata noop entries. It computes the delta and records
// it directly.
//
// Anything else (kCreate-from-migrate, partial-txn chain members, malformed entries) falls
// through to the Layer 3 OplogEntry::parse path inside DeltaAccumulator.

// Helper used by the fast lanes to accumulate per-uuid deltas. Same semantics as the homonymous
// helper in `replicated_fast_count_delta_utils.cpp` (private there); duplicated here to keep
// the fast lanes self-contained.
void recordCollectionReplicatedMetadataDelta(
    const UUID& uuid,
    const CollectionReplicatedMetadata& metadataDelta,
    ReplicatedMetadataDeltas& replicatedMetadataDeltasOut) {
    auto [it, inserted] = replicatedMetadataDeltasOut.try_emplace(
        uuid, ReplicatedMetadataDelta{metadataDelta, DDLState::kNone});
    if (!inserted) {
        it->second.metadata = it->second.metadata + metadataDelta;
    }
}

// Fields we read from a raw oplog BSON during the fast lanes. References live inside `raw`. The
// caller must keep that BSONObj alive.
struct ScanFields {
    BSONElement op, ns, ui, m, o, o2, ts, container;
};

// Single forward iteration over `raw`, capturing only the fields the fast lanes need. Also
// enforces the SERVER-125723 invariant that no entries carry a `tid` field.
ScanFields extractScanFields(const BSONObj& raw) {
    ScanFields v;
    // Dispatch on field-name length first, then on bytes. Avoids std::string_view operator==
    // (length + memcmp) per BSON field. Fields outside our set hit the default case in O(1).
    for (const auto& elem : raw) {
        const auto fname = elem.fieldNameStringData();
        switch (fname.size()) {
            case 1:
                if (fname[0] == 'm') {
                    v.m = elem;
                } else if (fname[0] == 'o') {
                    v.o = elem;
                }
                break;
            case 2: {
                const char a = fname[0], b = fname[1];
                if (a == 'o' && b == 'p') {
                    v.op = elem;
                } else if (a == 'o' && b == '2') {
                    v.o2 = elem;
                } else if (a == 'n' && b == 's') {
                    v.ns = elem;
                } else if (a == 'u' && b == 'i') {
                    v.ui = elem;
                } else if (a == 't' && b == 's') {
                    v.ts = elem;
                }
                break;
            }
            case 3:
                if (fname[0] == 't' && fname[1] == 'i' && fname[2] == 'd') {
                    // SERVER-125723: multi-tenancy is deprecated. The fast-scan path does not
                    // handle tenant prefixing or `tid` inheritance, so a tid here would silently
                    // produce wrong namespace comparisons. Fail fatally on encountering this
                    // unsupported data shape.
                    fassertFailed(12565801);
                }
                break;
            case 9:
                if (fname == "container"sv) {
                    v.container = elem;
                }
                break;
        }
    }
    return v;
}

bool isContainerOpType(std::string_view op) {
    return op.size() == 2 && op[0] == 'c' && (op[1] == 'i' || op[1] == 'u' || op[1] == 'd');
}

// Categorizes the `o.firstElement` of a `c` (command) entry.
enum class CommandKind {
    kMalformed,
    kApplyOps,
    kCommitTransaction,
    // Other commands processOplogEntry dispatches on (create, drop, renameCollection,
    // truncateRange): Layer 3 only.
    kInterestingOther,
    // Anything else (createIndexes, dropDatabase, collMod, etc.): produces no delta.
    kUnrelated,
};

CommandKind classifyCommand(BSONElement oElem, const BSONObj& raw) {
    if (!oElem.isABSONObj()) {
        return CommandKind::kMalformed;
    }
    const auto first = oElem.Obj().firstElement().fieldNameStringData();
    if (first == "applyOps"sv)
        return CommandKind::kApplyOps;
    if (first == "commitTransaction"sv)
        return CommandKind::kCommitTransaction;
    if (first == "create"sv || first == "drop"sv || first == "renameCollection"sv ||
        first == "truncateRange"sv) {
        return CommandKind::kInterestingOther;
    }
    // Anything else falls into the "produces no delta" bucket. This covers known no-delta
    // commands (createIndexes, dropDatabase, collMod, etc.) plus any unknown
    // command name a future writer may introduce. We deliberately classify the unknown case as
    // no-delta rather than fail loudly: older binaries scanning oplog written by newer ones will
    // not fail the cursor scan. Emit at DEBUG level 3 so the diagnostic is available when
    // explicitly requested but pays no cost (no arg evaluation, no redact) in production.
    LOGV2_DEBUG(12565803,
                3,
                "Fast-scan classifying command as no-delta unrelated",
                "command"_attr = first,
                "oplogEntry"_attr = redact(raw));
    return CommandKind::kUnrelated;
}

enum class FastDecision {
    kFastCountStoreSkip,
    kCountedNoDelta,
    kCrud,
    kApplyOps,
    kCommitTxn,
    kNoopRepair,
    kNeedsParse,
};

FastDecision classifyForFastLane(const ScanFields& f, const BSONObj& raw) {
    // A malformed or missing `ts` must never be counted as "processed" by a fast lane: only
    // entries whose `ts` is a real timestamp may advance `lastTimestamp`. Route anything else
    // to Layer 3 so `repl::OplogEntry::parse` surfaces the error.
    if (f.ts.type() != BSONType::timestamp) {
        return FastDecision::kNeedsParse;
    }
    if (f.op.type() != BSONType::string) {
        return FastDecision::kNeedsParse;
    }
    const auto opStr = f.op.valueStringData();

    if (opStr.size() == 1) {
        switch (opStr[0]) {
            case 'i':
            case 'u':
            case 'd':
                return FastDecision::kCrud;
            case 'n':
                if (f.o2.type() == BSONType::object && isRepairReplicatedMetadataO2(f.o2.Obj())) {
                    return FastDecision::kNoopRepair;
                }
                return FastDecision::kCountedNoDelta;
            case 'c':
                switch (classifyCommand(f.o, raw)) {
                    case CommandKind::kApplyOps:
                        return FastDecision::kApplyOps;
                    case CommandKind::kCommitTransaction:
                        return FastDecision::kCommitTxn;
                    case CommandKind::kInterestingOther:
                    case CommandKind::kMalformed:
                        return FastDecision::kNeedsParse;
                    case CommandKind::kUnrelated:
                        return FastDecision::kCountedNoDelta;
                }
                break;
        }
    } else if (opStr.size() == 2) {
        // Container ops (ci/cu/cd) and key material (km) never carry size metadata we count.
        const bool isContainerOp = isContainerOpType(opStr);
        if (isContainerOp || (opStr[0] == 'k' && opStr[1] == 'm')) {
            // Container ops targeting a replicated-fast-count ident are internal writes; skip
            // them without advancing lastTimestamp.
            if (isContainerOp && f.container.type() == BSONType::string &&
                ident::isReplicatedFastCountIdent(f.container.valueStringData())) {
                return FastDecision::kFastCountStoreSkip;
            }
            return FastDecision::kCountedNoDelta;
        }
    }
    return FastDecision::kNeedsParse;
}

// Layer 2: handle a single-op CRUD entry (op in {i,u,d}) on a user collection that carries an
// `m` object with `sz`. Returns boost::none if the entry doesn't fit the fast shape. The caller
// should fall through to Layer 3 in that case. Returns the number of size/count entries recorded
// (0 or 1) when handled.
boost::optional<int> tryRecordFastCrud(const ScanFields& f,
                                       const BSONObj& raw,
                                       ReplicatedMetadataDeltas& replicatedMetadataDeltasOut) {
    if (f.m.eoo()) {
        return 0;  // No `m` field → no delta possible from this entry. Counted as "processed".
    }
    if (f.m.type() != BSONType::object) {
        // SingleOpSizeMetadata is an object. A non-object `m` here is malformed; let Layer 3's
        // IDL parser surface the error.
        return boost::none;
    }
    const auto mObj = f.m.Obj();
    const auto szElem = mObj.getField(SingleOpSizeMetadata::kSzFieldName);
    const auto hElem = mObj.getField(SingleOpSizeMetadata::kHFieldName);
    if (szElem.eoo()) {
        if (!hElem.eoo()) {
            // A hash with no size delta is a contribution that cannot be folded in. Fall through
            // so Layer 3 reports it and skips the entry, keeping that in one place.
            return boost::none;
        }
        return 0;  // No `sz` field → no delta possible from this entry. Counted as "processed".
    }
    if (!szElem.isNumber()) {
        // `sz` must be numeric per SingleOpSizeMetadata. Anything else is
        // malformed; fall through to Layer 3.
        return boost::none;
    }
    if (!hElem.eoo() && hElem.type() != BSONType::numberLong) {
        // `h` must be numeric per SingleOpSizeMetadata. Anything else is malformed; fall through
        // to Layer 3.
        return boost::none;
    }
    if (f.ns.type() != BSONType::string) {
        return boost::none;
    }

    auto nss = NamespaceStringUtil::deserialize(
        boost::none, f.ns.valueStringData(), SerializationContext::stateDefault());
    // Layer 1 / Layer 2.5 already filtered fast-count-store namespaces upstream, so we can use
    // the cheaper local eligibility helper here.
    if (!isFastCountEligibleNonStore(nss)) {
        LOGV2_DEBUG(12565802,
                    3,
                    "Skipping size/count delta for ineligible namespace",
                    "ns"_attr = nss.toStringForErrorMsg(),
                    "opTime"_attr =
                        (f.ts.type() == BSONType::timestamp ? f.ts.timestamp().toString()
                                                            : std::string("none")),
                    "oplogEntry"_attr = redact(raw));
        return 0;
    }
    if (f.ui.eoo()) {
        // Missing `ui` is an invariant violation; let Layer 3 surface it via its existing
        // massert in `extractReplicatedMetadataForOpImpl` so the failure message stays in one
        // place.
        return boost::none;
    }
    const auto entryUuid = uassertStatusOK(UUID::parse(f.ui));
    int32_t countDelta;
    switch (f.op.valueStringData()[0]) {
        case 'i':
            countDelta = 1;
            break;
        case 'u':
            countDelta = 0;
            break;
        case 'd':
            countDelta = -1;
            break;
        default:
            MONGO_UNREACHABLE;
    }
    boost::optional<CollectionHash> hash;
    if (!hElem.eoo()) {
        hash = CollectionHash::deserialize(hElem);
    }
    recordCollectionReplicatedMetadataDelta(
        entryUuid,
        CollectionReplicatedMetadata{
            .sizeCount = CollectionSizeCount{.size = szElem.safeNumberInt(), .count = countDelta},
            .hash = hash},
        replicatedMetadataDeltasOut);
    return 1;
}

// Outcome of trying to fast-handle an applyOps entry in Layer 2.5.
struct FastApplyOpsOutcome {
    enum Kind {
        kFallThrough,
        kAllInternal,
        kProcessed,
    };
    Kind kind = kFallThrough;
    int processed = 0;
};

// Layer 2.5: handle a non-partial `applyOps` whose inner ops are simple CRUD (i/u/d) with their
// own `m` size metadata and `ui`, and/or container ops (ci/cu/cd). The caller must not have an
// active partial-txn chain.
//
// Inner ops that target the internal fast-count-store (a fast-count-store namespace, or a
// container op on a replicated-fast-count ident) are tracked separately. If every inner op is
// internal the outcome is `kAllInternal`, skip the entry.
// Otherwise the outcome is `kProcessed`: internal inner ops are dropped silently, container ops on
// other idents contribute no delta but still advance the checkpoint, and user-collection CRUD
// deltas are recorded.
FastApplyOpsOutcome tryFastApplyOps(const ScanFields& f,
                                    ReplicatedMetadataDeltas& replicatedMetadataDeltasOut) {
    const auto oObj = f.o.Obj();

    // Prepared applyOps hold their deltas until the matching commitTransaction. The prepare entry
    // itself contributes zero deltas. TxnDeltaBuffer also returns 0 in this case (after clearing
    // any active chain). Caller's `!isTrackingChain()` gate guarantees no chain to clear, so we
    // just record 0 (counted as processed, ts advances).
    if (oObj.getField("prepare"sv).trueValue()) {
        return {FastApplyOpsOutcome::kProcessed, 0};
    }
    // Partial-transaction members must go through Layer 3: one OplogEntry::parse to seed the
    // chain in TxnDeltaBuffer, after which subsequent chain entries flow through Layer 3 because
    // `isTrackingChain()` returns true.
    if (oObj.getField("partialTxn"sv).trueValue()) {
        return {FastApplyOpsOutcome::kFallThrough};
    }

    const auto innerArrayElem = oObj.firstElement();
    if (!innerArrayElem.isABSONObj()) {
        return {FastApplyOpsOutcome::kFallThrough};
    }
    const auto innerArray = innerArrayElem.Obj();

    // Accumulate into a local map so that if a later inner op forces a Layer 3 fall-through, the
    // earlier inner ops' deltas don't double-count when Layer 3 reprocesses the whole applyOps.
    ReplicatedMetadataDeltas localDeltas;
    bool sawNonInternalOp = false;
    int processed = 0;

    for (const auto& innerElem : innerArray) {
        if (!innerElem.isABSONObj()) {
            return {FastApplyOpsOutcome::kFallThrough};
        }
        const BSONObj innerRaw = innerElem.Obj();
        auto innerF = extractScanFields(innerRaw);
        // Inner ops in an applyOps inherit `ui` and `m` from the outer entry when they don't
        // carry them locally.
        if (innerF.ui.eoo()) {
            innerF.ui = f.ui;
        }
        if (innerF.m.eoo()) {
            innerF.m = f.m;
        }

        // Layer 2.5 handles inner CRUD (i/u/d) and container ops (ci/cu/cd). Anything else (nested
        // applyOps, kCreate/kDrop, truncateRange, etc.) requires the full dispatch.
        if (innerF.op.type() != BSONType::string) {
            return {FastApplyOpsOutcome::kFallThrough};
        }
        const auto innerOp = innerF.op.valueStringData();

        // Container ops (ci/cu/cd) carry no collection size/count delta. Mirrors the bare-container
        // handling in classifyForFastLane().
        if (isContainerOpType(innerOp)) {
            if (innerF.container.type() != BSONType::string) {
                return {FastApplyOpsOutcome::kFallThrough};
            }
            if (ident::isReplicatedFastCountIdent(innerF.container.valueStringData())) {
                // Internal fast-count-store inner op; skip it without advancing the checkpoint, to
                // avoid the feedback loop.
                continue;
            }
            // Container op on any other ident (e.g. an index container). No delta, but it is a real
            // replicated op, so the entry must still advance the checkpoint timestamp.
            sawNonInternalOp = true;
            continue;
        }

        if (innerOp.size() != 1) {
            return {FastApplyOpsOutcome::kFallThrough};
        }
        const char ch = innerOp[0];
        if (ch != 'i' && ch != 'u' && ch != 'd') {
            return {FastApplyOpsOutcome::kFallThrough};
        }

        sawNonInternalOp = true;
        auto handled = tryRecordFastCrud(innerF, innerRaw, localDeltas);
        if (!handled) {
            // Inner op had a shape Layer 2 couldn't handle. Bail out so Layer 3 can reprocess
            // from scratch. localDeltas is discarded, avoiding any double-counting.
            return {FastApplyOpsOutcome::kFallThrough};
        }
        processed += *handled;
    }

    if (!sawNonInternalOp) {
        // Every inner op was on the fast-count-store. Skip the entry entirely.
        return {FastApplyOpsOutcome::kAllInternal};
    }

    for (const auto& [uuid, delta] : localDeltas) {
        recordCollectionReplicatedMetadataDelta(uuid, delta.metadata, replicatedMetadataDeltasOut);
    }
    return {FastApplyOpsOutcome::kProcessed, processed};
}

// Layer 2.5: handle a `commitTransaction` entry by reading the `m` array variant directly.
// Returns boost::none if the shape is unexpected; `m` absent yields 0.
boost::optional<int> tryFastCommitTxn(const ScanFields& f,
                                      ReplicatedMetadataDeltas& replicatedMetadataDeltasOut) {
    if (f.m.eoo()) {
        return 0;
    }
    if (f.m.type() != BSONType::array) {
        return boost::none;
    }
    ReplicatedMetadataDeltas localDeltas;
    int processed = 0;
    for (const auto& mElem : f.m.Obj()) {
        if (!mElem.isABSONObj()) {
            return boost::none;
        }
        const auto mObj = mElem.Obj();
        const auto uuidElem = mObj.getField(MultiOpSizeMetadata::kUuidFieldName);
        const auto szElem = mObj.getField(MultiOpSizeMetadata::kSzFieldName);
        const auto ctElem = mObj.getField(MultiOpSizeMetadata::kCtFieldName);
        const auto hElem = mObj.getField(MultiOpSizeMetadata::kHFieldName);
        if (uuidElem.eoo() || szElem.eoo() || ctElem.eoo()) {
            return boost::none;
        }
        if (!hElem.eoo() && hElem.type() != BSONType::numberLong) {
            // `h` must be a BSON long per MultiOpSizeMetadata. Anything else is malformed; fall
            // through to Layer 3.
            return boost::none;
        }
        const auto uuid = uassertStatusOK(UUID::parse(uuidElem));
        boost::optional<CollectionHash> hash;
        if (!hElem.eoo()) {
            hash = CollectionHash::deserialize(hElem);
        }
        recordCollectionReplicatedMetadataDelta(
            uuid,
            CollectionReplicatedMetadata{.sizeCount =
                                             CollectionSizeCount{.size = szElem.safeNumberLong(),
                                                                 .count = ctElem.safeNumberLong()},
                                         .hash = hash},
            localDeltas);
        ++processed;
    }
    for (const auto& [uuid, delta] : localDeltas) {
        recordCollectionReplicatedMetadataDelta(uuid, delta.metadata, replicatedMetadataDeltasOut);
    }
    return processed;
}

// The uuid and metadata carried by a repairReplicatedMetadata o2 object.
struct NoopRepair {
    UUID uuid;
    CollectionReplicatedMetadata metadata;
    HashUpdateMode hashUpdateMode;
};

// Extracts the collection uuid and metadata from a repairReplicatedMetadata o2 object. Returns
// boost::none if the shape is malformed (missing/non-numeric fields, both `hDiff` and `hSet`,
// unparsable uuid). Unlike CRUD's `m`, a no-op's o2 isn't otherwise validated by replication, so a
// malformed repair entry is ignored (no delta) rather than treated as fatal.
boost::optional<NoopRepair> tryExtractNoopRepair(const BSONObj& o2Obj) {
    const auto uuidElem = o2Obj.getField("uuid"sv);
    const auto mElem = o2Obj.getField("m"sv);
    if (uuidElem.eoo() || !mElem.isABSONObj()) {
        return boost::none;
    }
    const auto mObj = mElem.Obj();
    const auto szElem = mObj.getField("sz"sv);
    const auto ctElem = mObj.getField("ct"sv);
    const auto hDiffElem = mObj.getField("hDiff"sv);
    const auto hSetElem = mObj.getField("hSet"sv);
    if (szElem.eoo() && ctElem.eoo() && hDiffElem.eoo() && hSetElem.eoo()) {
        return boost::none;
    }
    // `sz`, `ct`, `hDiff`, and `hSet` are each optional but a present field must be numeric;
    // malformed input invalidates the whole entry rather than partially applying it.
    const auto isMalformedNumber = [](const BSONElement& elem) {
        return !elem.eoo() && !elem.isNumber();
    };
    const auto isMalformedHash = [](const BSONElement& elem) {
        return !elem.eoo() && elem.type() != BSONType::numberLong;
    };
    if (isMalformedNumber(szElem) || isMalformedNumber(ctElem) || isMalformedHash(hDiffElem) ||
        isMalformedHash(hSetElem) || (!hDiffElem.eoo() && !hSetElem.eoo())) {
        return boost::none;
    }
    auto uuid = UUID::parse(uuidElem);
    if (!uuid.isOK()) {
        return boost::none;
    }
    const CollectionSizeCount sizeCount{.size = szElem.eoo() ? 0 : szElem.safeNumberLong(),
                                        .count = ctElem.eoo() ? 0 : ctElem.safeNumberLong()};
    if (!hSetElem.eoo()) {
        return NoopRepair{
            .uuid = uuid.getValue(),
            .metadata = {.sizeCount = sizeCount, .hash = CollectionHash::deserialize(hSetElem)},
            .hashUpdateMode = HashUpdateMode::kSet};
    }
    // An absent `hDiff` folds as the XOR identity so that the window's accumulated hash is
    // preserved.
    return NoopRepair{
        .uuid = uuid.getValue(),
        .metadata = {.sizeCount = sizeCount,
                     .hash = hDiffElem.eoo()
                         ? boost::optional<CollectionHash>{kEmptyCollectionValidationHash}
                         : CollectionHash::deserialize(hDiffElem)},
        .hashUpdateMode = HashUpdateMode::kFold};
}

// Layer 2: handle a no-op entry whose o2 repairs a collection's replicated metadata. A malformed
// o2 is ignored (no delta) rather than surfaced as an error. Always fully handled.
int tryRecordFastNoopRepair(const ScanFields& f,
                            ReplicatedMetadataDeltas& replicatedMetadataDeltasOut) {
    auto repair = tryExtractNoopRepair(f.o2.Obj());
    if (!repair) {
        return 0;
    }
    if (repair->hashUpdateMode == HashUpdateMode::kFold) {
        recordCollectionReplicatedMetadataDelta(
            repair->uuid, repair->metadata, replicatedMetadataDeltasOut);
        return 1;
    }
    // Size and count still add up, but the set hash overrides every hash contribution before it in
    // the window. Later contributions fold into the set value.
    auto& delta = replicatedMetadataDeltasOut[repair->uuid];
    delta.metadata.sizeCount = delta.metadata.sizeCount + repair->metadata.sizeCount;
    delta.metadata.hash = repair->metadata.hash;
    delta.hashUpdateMode = HashUpdateMode::kSet;
    return 1;
}

// Returns true if the oplog entry is a container operation on a replicated fast count ident.
bool isContainerOpOnFastCountIdent(const repl::OplogEntry& oplogEntry) {
    auto container = oplogEntry.getContainer();
    return container && ident::isReplicatedFastCountIdent(*container);
}
}  // namespace

boost::optional<int> TxnDeltaBuffer::tryConsume(const repl::OplogEntry& entry,
                                                ReplicatedMetadataDeltas& globalResult) {
    if (entry.getCommandType() != repl::OplogEntry::CommandType::kApplyOps) {
        if (_isTrackingActiveChain()) {
            LOGV2_DEBUG(12742700,
                        1,
                        "Discarding accumulated size and count for partial transaction chain; "
                        "encountered oplog entry that is not the terminal applyOps for the active "
                        "chain",
                        "lastOpTime"_attr = _txnChainState->lastOpTime,
                        "entry"_attr = redact(entry.toBSONForLogging()),
                        "entryTxnNumber"_attr = entry.getTxnNumber(),
                        "entryLsid"_attr = entry.getSessionId());
            _clearTxnChainState();
        }
        return boost::none;
    }

    if (_hasActiveChainConflict(entry)) {
        LOGV2_DEBUG(12742701,
                    1,
                    "Discarding accumulated size and count for partial transaction chain; "
                    "encountered applyOps from a different chain",
                    "lastOpTime"_attr = _txnChainState->lastOpTime,
                    "entryPrevOpTime"_attr = entry.getPrevWriteOpTimeInTransaction(),
                    "entry"_attr = redact(entry.toBSONForLogging()));
        _clearTxnChainState();
    }

    if (entry.shouldPrepare()) {
        _clearTxnChainState();
        return 0;
    }

    if (entry.isPartialTransaction()) {
        if (!_isTrackingActiveChain()) {
            _txnChainState = TxnChainState{.lastOpTime = entry.getOpTime()};
        } else {
            _txnChainState->lastOpTime = entry.getOpTime();
        }
        return processOplogEntry(entry, _txnChainState->deltas);
    }

    if (!_isTrackingActiveChain()) {
        return boost::none;
    }

    int n = processOplogEntry(entry, _txnChainState->deltas);
    mergeDeltas(_txnChainState->deltas, globalResult);
    _clearTxnChainState();
    return n;
}

bool TxnDeltaBuffer::_hasActiveChainConflict(const repl::OplogEntry& entry) const {
    if (!_txnChainState.has_value()) {
        return false;
    }
    auto prevOpTime = entry.getPrevWriteOpTimeInTransaction();
    return !prevOpTime || *prevOpTime != _txnChainState->lastOpTime;
}

bool TxnDeltaBuffer::_isTrackingActiveChain() const {
    return _txnChainState.has_value();
}

void TxnDeltaBuffer::_clearTxnChainState() {
    _txnChainState = boost::none;
}

int DeltaAccumulator::consume(const repl::OplogEntry& oplogEntry,
                              ReplicatedMetadataDeltas& globalResult) {
    if (auto n = _txnBuffer.tryConsume(oplogEntry, globalResult)) {
        return *n;
    }
    return processOplogEntry(oplogEntry, globalResult);
}

StreamingOplogDeltaAccumulator::StreamingOplogDeltaAccumulator(Options options)
    : _options(std::move(options)) {}

void StreamingOplogDeltaAccumulator::consumeRecord(const Record& rec) {
    dassert(!_finished, "consumeRecord called after finish()");
    // Attribute the record's raw bytes to the oplog UUID before parsing or filtering. Every
    // record physically present in the oplog contributes to the oplog collection's size,
    // including writes to the fast-count internal collections themselves. Those internal
    // entries are filtered out of per-collection accumulation below, but their bytes remain
    // counted against the oplog UUID.
    _result.deltas[_options.oplogUuid].metadata.sizeCount.size +=
        static_cast<int64_t>(rec.data.size());
    _result.deltas[_options.oplogUuid].metadata.sizeCount.count += 1;

    const auto raw = rec.data.toBson();

    // Fast lanes (Layers 1 & 2 / 2.5) only run when no partial-transaction chain is being
    // buffered. While a chain is open, every entry must flow through DeltaAccumulator so its
    // abandon/merge invariants stay correct.
    if (!_deltaAccumulator.isTrackingChain()) {
        const auto fields = extractScanFields(raw);
        switch (classifyForFastLane(fields, raw)) {
            case FastDecision::kFastCountStoreSkip:
                if (_options.isCheckpoint) {
                    recordCheckpointOplogEntrySkipped();
                }
                return;
            case FastDecision::kCountedNoDelta:
                _result.lastTimestamp = fields.ts.timestamp();
                if (_options.isCheckpoint) {
                    recordCheckpointOplogEntryProcessed();
                    recordCheckpointSizeCountEntryProcessed(0);
                }
                return;
            case FastDecision::kCrud:
                if (auto handled = tryRecordFastCrud(fields, raw, _result.deltas)) {
                    _result.lastTimestamp = fields.ts.timestamp();
                    if (_options.isCheckpoint) {
                        recordCheckpointOplogEntryProcessed();
                        recordCheckpointSizeCountEntryProcessed(*handled);
                    }
                    return;
                }
                break;
            case FastDecision::kApplyOps: {
                const auto outcome = tryFastApplyOps(fields, _result.deltas);
                if (outcome.kind == FastApplyOpsOutcome::kFallThrough) {
                    break;
                }
                if (outcome.kind == FastApplyOpsOutcome::kAllInternal) {
                    if (_options.isCheckpoint) {
                        recordCheckpointOplogEntrySkipped();
                    }
                    return;
                }
                _result.lastTimestamp = fields.ts.timestamp();
                if (_options.isCheckpoint) {
                    recordCheckpointOplogEntryProcessed();
                    recordCheckpointSizeCountEntryProcessed(outcome.processed);
                }
                return;
            }
            case FastDecision::kNoopRepair: {
                const int handled = tryRecordFastNoopRepair(fields, _result.deltas);
                _result.lastTimestamp = fields.ts.timestamp();
                if (_options.isCheckpoint) {
                    recordCheckpointOplogEntryProcessed();
                    recordCheckpointSizeCountEntryProcessed(handled);
                }
                return;
            }
            case FastDecision::kCommitTxn:
                if (auto handled = tryFastCommitTxn(fields, _result.deltas)) {
                    _result.lastTimestamp = fields.ts.timestamp();
                    if (_options.isCheckpoint) {
                        recordCheckpointOplogEntryProcessed();
                        recordCheckpointSizeCountEntryProcessed(*handled);
                    }
                    return;
                }
                break;
            case FastDecision::kNeedsParse:
                break;
        }
    }

    const auto entry = massertStatusOK(repl::OplogEntry::parse(raw));
    if (isContainerOpOnFastCountIdent(entry)) {
        if (_options.isCheckpoint) {
            recordCheckpointOplogEntrySkipped();
        }
        return;
    }
    dassert(!_result.lastTimestamp || entry.getTimestamp() > *_result.lastTimestamp,
            "StreamingOplogDeltaAccumulator requires entries in strictly increasing timestamp "
            "order");
    _result.lastTimestamp = entry.getTimestamp();
    int n = _deltaAccumulator.consume(entry, _result.deltas);
    if (_options.isCheckpoint) {
        recordCheckpointOplogEntryProcessed();
        recordCheckpointSizeCountEntryProcessed(n);
    }
}

OplogScanResult StreamingOplogDeltaAccumulator::finish() {
    dassert(!_finished, "finish() called twice on the same accumulator");
    _finished = true;
    if (_options.isCheckpoint && !_result.lastTimestamp) {
        _result.deltas.erase(_options.oplogUuid);
    }
    return std::move(_result);
}

OplogScanResult aggregateReplicatedMetadataDeltasInOplog(SeekableRecordCursor& oplogCursor,
                                                         const Timestamp& seekAfterTS,
                                                         UUID oplogUuid,
                                                         bool isCheckpoint,
                                                         boost::optional<Timestamp> scanThroughTS) {
    StreamingOplogDeltaAccumulator acc({
        .isCheckpoint = isCheckpoint,
        .oplogUuid = oplogUuid,
    });
    RecordId seekRid =
        massertStatusOK(record_id_helpers::keyForOptime(seekAfterTS, KeyFormat::Long));
    for (auto rec = oplogCursor.seek(seekRid, SeekableRecordCursor::BoundInclusion::kExclude); rec;
         rec = oplogCursor.next()) {
        if (scanThroughTS && rec->id.getLong() > scanThroughTS->asLL()) {
            break;
        }
        acc.consumeRecord(*rec);
    }
    return acc.finish();
}

}  // namespace mongo::replicated_fast_count
