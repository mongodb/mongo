// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/exec/agg/change_stream_end_of_transaction_stage.h"

#include "mongo/bson/bsontypes.h"
#include "mongo/db/change_stream_metrics_util.h"
#include "mongo/db/exec/agg/change_stream_handle_topology_change_v2_stage.h"
#include "mongo/db/exec/agg/document_source_to_stage_registry.h"
#include "mongo/db/exec/container_size_helper.h"
#include "mongo/db/exec/document_value/value.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/pipeline/change_stream.h"
#include "mongo/db/pipeline/change_stream_end_of_transaction_backfill_required_info.h"
#include "mongo/db/pipeline/change_stream_helpers.h"
#include "mongo/db/pipeline/document_source_change_stream.h"
#include "mongo/db/pipeline/document_source_change_stream_end_of_transaction.h"
#include "mongo/db/pipeline/pipeline.h"
#include "mongo/db/query/query_knob_descriptors_execution.h"
#include "mongo/idl/idl_parser.h"
#include "mongo/logv2/log.h"
#include "mongo/logv2/log_severity_suppressor.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/str.h"

#include <algorithm>
#include <compare>
#include <cstdint>
#include <deque>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <boost/smart_ptr/intrusive_ptr.hpp>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQuery

namespace mongo {

// Rate-limits the eviction/dropping of stale end-of-transaction log messages to once per
// second.
logv2::SeveritySuppressor evictedRequiredSeveritySuppressor{
    Seconds{1}, logv2::LogSeverity::Warning(), logv2::LogSeverity::Debug(2)};
logv2::SeveritySuppressor evictedWhenAvailableSeveritySuppressor{
    Seconds{1}, logv2::LogSeverity::Info(), logv2::LogSeverity::Debug(2)};

boost::intrusive_ptr<exec::agg::Stage> documentSourceChangeStreamEndOfTransactionToStageFn(
    const boost::intrusive_ptr<DocumentSource>& documentSource) {
    auto* endOfTransactionDS =
        dynamic_cast<DocumentSourceChangeStreamEndOfTransaction*>(documentSource.get());

    tassert(
        13766910, "expected 'DocumentSourceChangeStreamEndOfTransaction' type", endOfTransactionDS);

    return make_intrusive<exec::agg::ChangeStreamEndOfTransactionStage>(
        endOfTransactionDS->kStageName,
        endOfTransactionDS->getExpCtx(),
        endOfTransactionDS->getUserPipeline());
}

namespace exec::agg {

void resetEvictionLogSeveritySuppressors_forTest(ClockSource* cs) {
    evictedRequiredSeveritySuppressor.resetWithClockSource_forTest(cs);
    evictedWhenAvailableSeveritySuppressor.resetWithClockSource_forTest(cs);
}

// Forces the backfill kickback on every accounting control event.
MONGO_FAIL_POINT_DEFINE(changeStreamEndOfTransactionForceBackfill);

REGISTER_AGG_STAGE_MAPPING(_internalChangeStreamEndOfTransaction,
                           DocumentSourceChangeStreamEndOfTransaction::id,
                           documentSourceChangeStreamEndOfTransactionToStageFn)

namespace {
using namespace std::literals::string_view_literals;

constexpr std::string_view kShardIdField = "shardId"sv;
constexpr std::string_view kCollectionParticipantsField = "collectionParticipants"sv;
constexpr std::string_view kDatabaseParticipantsField = "databaseParticipants"sv;
constexpr std::string_view kClusterParticipantsField = "clusterParticipants"sv;

// Asserts that 'fieldName' of 'document' has the expected type and returns its value.
Value assertFieldType(const Document& document,
                      std::string_view fieldName,
                      BSONType expectedType,
                      int code) {
    const auto val = document[fieldName];
    uassert(code,
            str::stream() << "expected \"" << fieldName << "\" field to have type "
                          << typeName(expectedType) << ", instead found type "
                          << typeName(val.getType()),
            val.getType() == expectedType);
    return val;
}

// Parses an array of shard ids, ignoring any non-string entries.
std::set<ShardId> parseShardArray(const Value& value) {
    std::set<ShardId> shards;
    if (value.getType() != BSONType::array) {
        return shards;
    }
    for (const auto& shard : value.getArray()) {
        if (shard.getType() == BSONType::string) {
            shards.emplace(std::string(shard.getStringData()));
        }
    }
    return shards;
}

// Parses a map from name to an array of indexes into 'clusterParticipants', resolving each index to
// its shard id. Ignores non-array entries and indexes that are not ints referring to a shard id in
// 'clusterParticipants' (which holds an empty id for each non-string entry, to keep positions).
std::map<std::string, std::set<ShardId>> parseParticipantMap(
    const Value& value, const std::vector<ShardId>& clusterParticipants) {
    std::map<std::string, std::set<ShardId>> participants;
    if (value.getType() != BSONType::object) {
        return participants;
    }
    const Document& document = value.getDocument();
    for (auto it = document.fieldIterator(); it.more();) {
        const auto [name, indexes] = it.next();
        auto& shards = participants[std::string{name}];
        if (indexes.getType() != BSONType::array) {
            continue;
        }
        for (const auto& index : indexes.getArray()) {
            if (index.getType() == BSONType::numberInt && index.getInt() >= 0 &&
                static_cast<size_t>(index.getInt()) < clusterParticipants.size() &&
                clusterParticipants[index.getInt()].isValid()) {
                shards.insert(clusterParticipants[index.getInt()]);
            }
        }
    }
    return participants;
}

// Returns whether the resume token 'a' sorts strictly after 'b' by stream position. Used to break
// ties between accounting records that share a cluster time so the completing record does not
// depend on arrival order. Tokens with different versions are incomparable; fall back to the raw
// encoding so the choice stays deterministic.
bool resumeTokenSortsAfter(const Value& a, const Value& b) {
    const auto cmp = ResumeToken::parse(a.getDocument()).getData() <=>
        ResumeToken::parse(b.getDocument()).getData();
    if (cmp != std::partial_ordering::unordered) {
        return cmp == std::partial_ordering::greater;
    }
    return Value::compare(a, b, nullptr) > 0;
}
}  // namespace

EndOfTransactionAggregator::EndOfTransactionAggregator(
    const boost::intrusive_ptr<ExpressionContext>& expCtx)
    : _changeStream(ChangeStream::buildFromExpressionContext(expCtx)) {}

EndOfTransactionAggregator::~EndOfTransactionAggregator() {
    dassert(_entries.size() == _byMaxTs.size());
    if (!_entries.empty()) {
        change_stream::endOfTransactionSynthesisTransactionsTracked().add(
            -static_cast<int64_t>(_entries.size()));
        int64_t bytes = 0;
        for (const auto& entry : _entries) {
            bytes += static_cast<int64_t>(entry.second.approxSizeBytes);
        }
        if (bytes != 0) {
            change_stream::endOfTransactionSynthesisTransactionsTrackedBytes().add(-bytes);
        }
    }
}

EndOfTransactionScopes EndOfTransactionScopes::createFromDocument(const Document& scopes) {
    EndOfTransactionScopes result;
    result.shardId = assertFieldType(scopes, kShardIdField, BSONType::string, 13766901).getString();
    // The participant maps refer to shards by their position in 'clusterParticipants'.
    std::vector<ShardId> clusterParticipants;
    if (const auto cluster = scopes[kClusterParticipantsField];
        cluster.getType() == BSONType::array) {
        for (const auto& shard : cluster.getArray()) {
            clusterParticipants.emplace_back(
                shard.getType() == BSONType::string ? std::string(shard.getStringData()) : "");
        }
    }
    result.collectionParticipants =
        parseParticipantMap(scopes[kCollectionParticipantsField], clusterParticipants);
    result.databaseParticipants =
        parseParticipantMap(scopes[kDatabaseParticipantsField], clusterParticipants);
    result.clusterParticipants = parseShardArray(scopes[kClusterParticipantsField]);
    return result;
}

EndOfTransactionControlEvent EndOfTransactionControlEvent::createFromDocument(
    const Document& event) {
    const auto scopes = event[DocumentSourceChangeStream::kEndOfTransactionScopesField];
    tassert(13766915,
            "accounting control event is missing its 'endOfTransactionScopes' metadata",
            scopes.getType() == BSONType::object);

    EndOfTransactionControlEvent result;
    result.clusterTime =
        assertFieldType(
            event, DocumentSourceChangeStream::kClusterTimeField, BSONType::timestamp, 13766912)
            .getTimestamp();
    result.wallTime =
        assertFieldType(event, DocumentSourceChangeStream::kWallTimeField, BSONType::date, 13766913)
            .getDate();
    result.lsid = LogicalSessionId::parse(
        assertFieldType(event, DocumentSourceChangeStream::kLsidField, BSONType::object, 13766904)
            .getDocument()
            .toBson(),
        IDLParserContext("EndOfTransactionControlEvent"));
    result.txnNumber =
        assertFieldType(
            event, DocumentSourceChangeStream::kTxnNumberField, BSONType::numberLong, 13766905)
            .getLong();
    if (const auto commitTimestamp = event[DocumentSourceChangeStream::kCommitTimestampField];
        commitTimestamp.getType() == BSONType::timestamp) {
        result.commitTimestamp = commitTimestamp.getTimestamp();
    }
    result.scopes = EndOfTransactionScopes::createFromDocument(scopes.getDocument());
    return result;
}

Document EndOfTransactionControlEvent::toDocument(const Value& resumeToken,
                                                  bool showExpandedEvents,
                                                  bool showCommitTimestamp) const {
    // Share the event assembly with the shard-side event transform so the two paths cannot drift.
    return change_stream::makeEndOfTransactionChangeEvent(resumeToken,
                                                          clusterTime,
                                                          wallTime,
                                                          lsid,
                                                          txnNumber,
                                                          commitTimestamp,
                                                          showExpandedEvents,
                                                          showCommitTimestamp);
}

bool EndOfTransactionControlEvent::operator==(const EndOfTransactionControlEvent& other) const {
    return clusterTime == other.clusterTime && wallTime == other.wallTime && lsid == other.lsid &&
        txnNumber == other.txnNumber && commitTimestamp == other.commitTimestamp &&
        scopes == other.scopes;
}

std::set<ShardId> EndOfTransactionAggregator::_expectedShardsForWatchedScope(
    const EndOfTransactionScopes& scopes) const {
    const boost::optional<NamespaceString> watchedNss = _changeStream.getNamespace();
    switch (_changeStream.getChangeStreamType()) {
        case ChangeStreamType::kCollection: {
            // Collection-scoped stream: the participants of the watched namespace.
            const NamespaceString& nss = *watchedNss;
            const std::string key = str::stream()
                << nss.dbName().db(omitTenant) << "." << nss.coll();
            const auto it = scopes.collectionParticipants.find(key);
            return it == scopes.collectionParticipants.end() ? std::set<ShardId>{} : it->second;
        }
        case ChangeStreamType::kDatabase: {
            // Database-scoped stream: the participants of the watched database.
            const std::string db{watchedNss->dbName().db(omitTenant)};
            const auto it = scopes.databaseParticipants.find(db);
            return it == scopes.databaseParticipants.end() ? std::set<ShardId>{} : it->second;
        }
        case ChangeStreamType::kAllDatabases:
            // Whole-cluster stream: every shard that wrote transaction data.
            return scopes.clusterParticipants;
    }
    MONGO_UNREACHABLE_TASSERT(13766911);
}

bool EndOfTransactionAggregator::isFromWatchedScopeParticipant(
    const EndOfTransactionScopes& scopes) const {
    // The record's shardId must be a participant of the watched scope; a shard that wrote only
    // other collections is not, even though its record names them.
    return _expectedShardsForWatchedScope(scopes).contains(scopes.shardId);
}

boost::optional<CompletedEndOfTransaction> EndOfTransactionAggregator::tryCompleteTransaction(
    const EndOfTransactionControlEvent& controlEvent, const Value& sortKey) {
    // Only track transactions whose metadata references the watched scope. A transaction that does
    // not touch the scope can never complete for it, so it must not create an entry. The shard
    // withholds accounting records for scopes it does not cover, so a record that reaches the
    // router always references the watched scope; assert that in debug builds. The guard below
    // keeps the stage failing closed in release builds, where an empty 'expected' would otherwise
    // make 'std::includes' below report completion immediately and emit an event for an unrelated
    // transaction.
    const std::set<ShardId> expected = _expectedShardsForWatchedScope(controlEvent.scopes);
    dassert(!expected.empty(), "accounting control event does not reference the watched scope");
    if (expected.empty()) {
        return boost::none;
    }

    // Ignore records emitted by shards that are not participants of the watched scope. The shard
    // withholds such records, so this is defensive: accepting one would create an entry that no
    // expected record can complete once the expected participants' records have erased it, growing
    // the router-side state without bound.
    if (!expected.contains(controlEvent.scopes.shardId)) {
        return boost::none;
    }

    const EndOfTransactionTxnId key{controlEvent.lsid, controlEvent.txnNumber};
    auto [it, inserted] = _entries.try_emplace(key);
    auto& entry = it->second;
    entry.expected = std::move(expected);
    entry.seen.insert(controlEvent.scopes.shardId);
    // The accounting records of a transaction are not guaranteed to arrive in ascending
    // (clusterTime, txnOpIndex) order, so keep the record with the largest commit-entry timestamp
    // rather than the last one observed. The synthesized event must sort at or after the resume
    // point, which requires the largest timestamp; a smaller one would suppress a live event. When
    // two records share a cluster time, the one with the larger stream position (sort key) wins, so
    // the choice stays independent of arrival order.
    if (inserted || controlEvent.clusterTime > entry.completingRecord.clusterTime ||
        (controlEvent.clusterTime == entry.completingRecord.clusterTime &&
         resumeTokenSortsAfter(sortKey, entry.completingSortKey))) {
        entry.completingRecord = controlEvent;
        entry.completingSortKey = sortKey;
        // Keep the age index keyed by the entry's age: its current maxTs
        // ('completingRecord.clusterTime'), but never before the age floor. Multimap keys are
        // immutable, so a changed age is a re-insert; the stored iterator is replaced accordingly.
        const Timestamp age = std::max(controlEvent.clusterTime, _ageFloor);
        if (inserted) {
            entry.ageIndexPosition = _byMaxTs.emplace(age, key);
        } else if (entry.ageIndexPosition->first != age) {
            _byMaxTs.erase(entry.ageIndexPosition);
            entry.ageIndexPosition = _byMaxTs.emplace(age, key);
        }
    }
    // Both containers are now in sync; only then update the metrics. The tracked-bytes metric is
    // adjusted by the delta, so this covers both a fresh insert and a mutation of a tracked entry.
    if (inserted) {
        change_stream::endOfTransactionSynthesisTransactionsTracked().add(1);
    }
    _updateEntrySizeMetric(entry, _estimateEntrySizeInBytes(entry));

    // The transaction is complete for the watched scope once every expected participant has been
    // observed or is no longer a cluster member. Membership is set-based, so a re-observed record
    // for the same shard is idempotent.
    std::set<ShardId> removed;
    if (!_isComplete(entry, removed)) {
        return boost::none;
    }

    CompletedEndOfTransaction result{
        std::move(entry.completingRecord), std::move(entry.completingSortKey), std::move(removed)};
    _eraseEntry(it);
    return result;
}

bool EndOfTransactionAggregator::_isComplete(const PendingTransaction& entry,
                                             std::set<ShardId>& removed) const {
    for (const ShardId& shard : entry.expected) {
        if (entry.seen.contains(shard)) {
            continue;
        }
        if (!_isShardAvailableFn(shard)) {
            // A removed shard's events are lost by design; do not wait for its record.
            removed.insert(shard);
            continue;
        }
        return false;
    }
    return true;
}

size_t EndOfTransactionAggregator::_estimateEntrySizeInBytes(const PendingTransaction& entry) {
    // A coarse best-effort estimate. Shallow struct sizes come from 'sizeof'; the string payloads
    // owned by the shard ids and the participant-map keys are added explicitly because 'ShardId'
    // and 'std::string' do not include their heap storage in 'sizeof'.
    size_t bytes = sizeof(PendingTransaction);

    auto addShardSet = [&bytes](const std::set<ShardId>& shards) {
        bytes += container_size_helper::estimateObjectSizeInBytes(shards);
        for (const auto& shard : shards) {
            bytes += shard.toString().size();
        }
    };

    auto addParticipantMap = [&bytes](const std::map<std::string, std::set<ShardId>>& map) {
        bytes += container_size_helper::estimateObjectSizeInBytes(map);
        for (const auto& [name, shards] : map) {
            bytes += name.size();
            bytes += container_size_helper::estimateObjectSizeInBytes(shards);
            for (const auto& shard : shards) {
                bytes += shard.toString().size();
            }
        }
    };

    addShardSet(entry.expected);
    addShardSet(entry.seen);

    const auto& scopes = entry.completingRecord.scopes;
    addParticipantMap(scopes.collectionParticipants);
    addParticipantMap(scopes.databaseParticipants);
    addShardSet(scopes.clusterParticipants);

    bytes += entry.completingSortKey.getApproximateSize();
    return bytes;
}

void EndOfTransactionAggregator::_updateEntrySizeMetric(PendingTransaction& entry,
                                                        size_t newSizeBytes) {
    const int64_t delta =
        static_cast<int64_t>(newSizeBytes) - static_cast<int64_t>(entry.approxSizeBytes);
    if (delta != 0) {
        change_stream::endOfTransactionSynthesisTransactionsTrackedBytes().add(delta);
    }
    entry.approxSizeBytes = newSizeBytes;
}

void EndOfTransactionAggregator::_eraseEntry(EntryMap::iterator it) {
    _byMaxTs.erase(it->second.ageIndexPosition);
    change_stream::endOfTransactionSynthesisTransactionsTrackedBytes().add(
        -static_cast<int64_t>(it->second.approxSizeBytes));
    _entries.erase(it);
    change_stream::endOfTransactionSynthesisTransactionsTracked().add(-1);
}

std::vector<EvictedTransaction> EndOfTransactionAggregator::evictOlderThan(Timestamp mergePosition,
                                                                           Seconds delay) {
    std::vector<EvictedTransaction> evicted;
    // Widen to 64 bits: 'secs' is 32-bit unsigned and 'maxTs.secs + delay' may overflow it.
    const int64_t mergeSecs = mergePosition.getSecs();
    while (!_byMaxTs.empty()) {
        const auto oldest = _byMaxTs.begin();
        // Strict: each timestamp's real time lies somewhere within its own second, so only a
        // merge position at least one whole second beyond 'maxTs.secs + delay' guarantees that
        // more than 'delay' seconds of oplog time have passed. A non-strict comparison could evict
        // an entry almost immediately when the delay is small.
        if (static_cast<int64_t>(oldest->first.getSecs()) + durationCount<Seconds>(delay) >=
            mergeSecs) {
            break;
        }
        auto it = _entries.find(oldest->second);
        tassert(13963501,
                "end-of-transaction age index refers to an entry that is not tracked",
                it != _entries.end());
        std::set<ShardId> missingShards;
        std::set_difference(it->second.expected.begin(),
                            it->second.expected.end(),
                            it->second.seen.begin(),
                            it->second.seen.end(),
                            std::inserter(missingShards, missingShards.end()));
        evicted.push_back(
            {it->first, it->second.completingRecord.clusterTime, std::move(missingShards)});
        _eraseEntry(it);
    }
    dassert(_entries.size() == _byMaxTs.size());
    return evicted;
}

void EndOfTransactionAggregator::dropTransaction(const LogicalSessionId& lsid,
                                                 TxnNumber txnNumber) {
    // Goes through _eraseEntry so the age index and the tracked gauge are both released.
    auto it = _entries.find(EndOfTransactionTxnId{lsid, txnNumber});
    if (it != _entries.end()) {
        _eraseEntry(it);
    }
}

ChangeStreamEndOfTransactionStage::ChangeStreamEndOfTransactionStage(
    std::string_view stageName,
    const boost::intrusive_ptr<ExpressionContext>& pExpCtx,
    std::shared_ptr<mongo::Pipeline> userPipeline)
    : Stage(stageName, pExpCtx),
      _aggregator(pExpCtx),
      _userPipeline(std::move(userPipeline)),
      _pbrtAdvancer([this](const Document& event) { _forwardPbrtToTopologyStage(event); }),
      _mergePositionProvider([this] { return _readMergePositionFromTopologyStage(); }),
      _showExpandedEvents(pExpCtx->getChangeStreamSpec() &&
                          pExpCtx->getChangeStreamSpec()->getShowExpandedEvents()),
      _showCommitTimestamp(pExpCtx->getChangeStreamSpec() &&
                           pExpCtx->getChangeStreamSpec()->getShowCommitTimestamp()),
      _endOfTransactionRequired(
          pExpCtx->getChangeStreamSpec() &&
          change_stream::isEndOfTransactionRequired(*pExpCtx->getChangeStreamSpec())),
      _ignoreRemovedShards(
          pExpCtx->getChangeStreamSpec() &&
          static_cast<bool>(pExpCtx->getChangeStreamSpec()->getIgnoreRemovedShards())) {
    // A bare spec (only in directly constructed unit tests) leaves no resume point; the
    // $changeStream parser always populates a start point in production.
    const auto& spec = pExpCtx->getChangeStreamSpec();
    if (spec &&
        (spec->getResumeAfter() || spec->getStartAfter() || spec->getStartAtOperationTime())) {
        _resumeToken = change_stream::resolveResumeTokenFromSpec(pExpCtx, *spec);
        _resumePoint = _resumeToken->clusterTime;
    } else {
        _resumeToken = boost::none;
        _resumePoint = Timestamp();
    }
    _scannedFrom = (spec && spec->getBackfillingStartAtOperationTime())
        ? *spec->getBackfillingStartAtOperationTime()
        : _resumePoint;

    if (_ignoreRemovedShards) {
        // Membership comes from the topology stage, not the live shard registry: the registry
        // refreshes independently of the stream, so a removal it observes early would discard
        // records that are still being delivered. The topology stage has handled everything up to
        // the record being processed, so its targeted set is the membership at that record.
        //
        // Availability is only consulted while a record of the transaction is processed. A
        // transaction that is already waiting only for a participant when that participant is
        // removed is not re-evaluated: no further record of it arrives, so it stays pending until
        // it is evicted.
        // TODO SERVER-141617: re-evaluate pending transactions when a participant is removed.
        _aggregator.setIsShardAvailableFn([this](const ShardId& shard) {
            auto* topologyStage = dynamic_cast<ChangeStreamHandleTopologyChangeV2Stage*>(pSource);
            tassert(
                13963601,
                "expected the end-of-transaction stage's source to be the topology-change stage",
                topologyStage);
            return topologyStage->getTargetedDataShards().contains(shard);
        });
    }

    // A lookback rebuild resumes from the client's token, so the results merger's high water mark
    // is seeded at the resume point while the records in [_scannedFrom, _resumePoint) are still
    // being delivered, and the mark only moves past the seed once every shard has really passed it.
    // Tracked entries from that range must therefore not look overdue before the scan has caught
    // up: age them from the resume point, which gives each 'delay' seconds of oplog time past it to
    // complete.
    if (_scannedFrom < _resumePoint) {
        _aggregator.setAgeFloor(_resumePoint);
    }

    _buildSubPipeline();
}

void ChangeStreamEndOfTransactionStage::setPbrtAdvancer_forTest(
    EndOfTransactionPbrtAdvancer advancer) {
    _pbrtAdvancer = std::move(advancer);
}

void ChangeStreamEndOfTransactionStage::setIsShardAvailableFn_forTest(
    EndOfTransactionIsShardAvailableFn isShardAvailableFn) {
    _aggregator.setIsShardAvailableFn(std::move(isShardAvailableFn));
}

void ChangeStreamEndOfTransactionStage::setMergePositionProvider_forTest(
    EndOfTransactionMergePositionProvider provider) {
    _mergePositionProvider = std::move(provider);
}

Timestamp ChangeStreamEndOfTransactionStage::_readMergePositionFromTopologyStage() {
    auto* topologyStage = dynamic_cast<ChangeStreamHandleTopologyChangeV2Stage*>(pSource);
    tassert(13963502,
            "expected the end-of-transaction stage's source to be the topology-change stage",
            topologyStage);
    return topologyStage->getEvictionProgress();
}

void ChangeStreamEndOfTransactionStage::_evictStaleTransactions() {
    if (_aggregator.size() == 0) {
        return;
    }

    const auto delay = Seconds(
        pExpCtx->getQueryKnobConfiguration().getChangeStreamEndOfTransactionEvictionDelaySeconds());
    const auto mergePosition = _mergePositionProvider();
    if (mergePosition.isNull()) {
        // No progress is known yet, so nothing can be overdue.
        return;
    }
    auto evicted = _aggregator.evictOlderThan(mergePosition, delay);
    if (evicted.empty()) {
        return;
    }

    // Counted in both modes, so that a 'required' stream failing here is observable through the
    // metric as well as through the error. The metric counts evicted aggregator entries, not
    // distinct transactions. A 'required' stream fails here, so each of its entries is counted
    // once. A 'whenAvailable' stream carries on: a record that arrives late for an evicted
    // transaction creates a new entry, which can be evicted and counted again.
    change_stream::endOfTransactionSynthesisTransactionsEvictedEntries().add(
        static_cast<int64_t>(evicted.size()));

    const auto& first = evicted.front();

    if (_endOfTransactionRequired) {
        // Entries were already removed, so the stage stays consistent when the stream fails. Only
        // the oldest evicted entry is named; the rest are counted.
        LOGV2_DEBUG(13963503,
                    evictedRequiredSeveritySuppressor().toInt(),
                    "Evicting stale end-of-transaction entry; failing change stream",
                    "lsid"_attr = first.txnId.first.toBSON(),
                    "txnNumber"_attr = first.txnId.second,
                    "maxTs"_attr = first.maxTs,
                    "mergePosition"_attr = mergePosition,
                    "delaySeconds"_attr = durationCount<Seconds>(delay),
                    "missingShards"_attr = first.missingShards,
                    "evictedCount"_attr = evicted.size());
        std::string missingShardsText;
        for (const auto& shardId : first.missingShards) {
            missingShardsText += (missingShardsText.empty() ? "" : ", ") + shardId.toString();
        }
        uasserted(ErrorCodes::ChangeStreamEndOfTransactionEvicted,
                  str::stream() << "Change stream with 'showEndOfTransaction: required' could not "
                                   "observe every participant of transaction "
                                << first.txnId.first.toBSON() << ":" << first.txnId.second
                                << " within " << durationCount<Seconds>(delay)
                                << " seconds of oplog time; missing shards: " << missingShardsText);
    }

    // One line per sweep, naming the oldest entry and counting the rest, so that a persistent
    // shard problem cannot flood the log with one line per transaction. 'evictedCount' counts
    // entries: a transaction whose record arrived late after an earlier eviction can appear again.
    LOGV2_DEBUG(13963504,
                evictedWhenAvailableSeveritySuppressor().toInt(),
                "Dropping stale end-of-transaction entry; endOfTransaction event will not be "
                "emitted",
                "lsid"_attr = first.txnId.first.toBSON(),
                "txnNumber"_attr = first.txnId.second,
                "maxTs"_attr = first.maxTs,
                "mergePosition"_attr = mergePosition,
                "delaySeconds"_attr = durationCount<Seconds>(delay),
                "missingShards"_attr = first.missingShards,
                "evictedCount"_attr = evicted.size());
}

void ChangeStreamEndOfTransactionStage::_forwardPbrtToTopologyStage(const Document& event) {
    // The synthesis stage is placed directly after the topology-change stage in the router part of
    // a V2 change stream pipeline, so its source must be that stage, which owns the results merger
    // whose post-batch resume token is advanced here.
    auto* topologyStage = dynamic_cast<ChangeStreamHandleTopologyChangeV2Stage*>(pSource);
    tassert(13766907,
            "expected the end-of-transaction stage's source to be the topology-change stage",
            topologyStage);
    topologyStage->advancePostBatchResumeToken(event);
    change_stream::endOfTransactionSynthesisPbrtBumps().add(1);
}

void ChangeStreamEndOfTransactionStage::doDispose() {
    if (_subExecPipeline) {
        _subExecPipeline->dispose();
        _subExecPipeline.reset();
    }
    _subExecQueue = nullptr;
    _userPipeline.reset();
}

void ChangeStreamEndOfTransactionStage::detachFromOperationContext() {
    if (_subExecPipeline) {
        _subExecPipeline->detachFromOperationContext();
    }
}

void ChangeStreamEndOfTransactionStage::reattachToOperationContext(OperationContext* opCtx) {
    if (_subExecPipeline) {
        _subExecPipeline->reattachToOperationContext(opCtx);
    }
}

void ChangeStreamEndOfTransactionStage::_buildSubPipeline() {
    if (!_userPipeline) {
        return;
    }

    // The extracted user stages have no source of their own. The queue stage provides one, letting
    // the same executable sub-pipeline be reused to feed each synthesized event through them.
    exec::agg::Pipeline::StageContainer stages;
    stages.push_back(make_intrusive<QueueStage>("$queue", pExpCtx, std::deque<GetNextResult>{}));
    for (const auto& userStage : _userPipeline->getSources()) {
        for (auto& stage : exec::agg::buildStages(userStage)) {
            exec::agg::stitchStage(*stage, stages.back().get());
            stages.push_back(stage);
        }
    }
    _subExecPipeline = std::make_unique<exec::agg::Pipeline>(std::move(stages), pExpCtx);
    _subExecQueue = static_cast<QueueStage*>(_subExecPipeline->getStages().front().get());
}

boost::optional<Document> ChangeStreamEndOfTransactionStage::_applyUserPipeline(
    const Document& event) {
    if (!_subExecPipeline) {
        return event;
    }

    _subExecQueue->emplace_back(GetNextResult(Document(event)));
    return _subExecPipeline->getNext();
}

GetNextResult ChangeStreamEndOfTransactionStage::doGetNext() {
    while (true) {
        GetNextResult next = pSource->getNext();

        if (!next.isAdvancedControlDocument()) {
            // Non-control results, including EOF and pause-execution, pass through unmodified. The
            // sweep also runs here so that an idle stream whose merge position keeps advancing
            // still evicts.
            _evictStaleTransactions();
            return next;
        }

        // Only "accounting" control events are expected here. Everything else is an error.
        const Document& controlEvent = next.getDocument();
        tassert(13766906,
                "change stream control event must be an accounting event",
                controlEvent.metadata().getChangeStreamControlEventType() ==
                    DocumentMetadataFields::ChangeStreamControlEventType::kAccounting);

        const auto opType = controlEvent[DocumentSourceChangeStream::kOperationTypeField];
        tassert(13766902,
                "change stream control event is missing a string 'operationType'",
                opType.getType() == BSONType::string);

        // An accounting control event must carry the 'endOfTransaction' operation type.
        tassert(13766903,
                str::stream() << "unexpected accounting control event operationType '"
                              << opType.getStringData() << "'; expected '"
                              << DocumentSourceChangeStream::kEndOfTransactionOpType << "'",
                opType.getStringData() == DocumentSourceChangeStream::kEndOfTransactionOpType);

        if (auto emitted = _handleAccountingControlEvent(controlEvent)) {
            return GetNextResult(std::move(*emitted));
        }

        // The accounting control event was swallowed; fetch the next input.
    }
}

ChangeStreamEndOfTransactionStage::LookbackOutcome
ChangeStreamEndOfTransactionStage::_handleRequiredLookback(
    const EndOfTransactionControlEvent& controlEvent, const Value& raisePosition) {
    if (!_aggregator.isFromWatchedScopeParticipant(controlEvent.scopes)) {
        return LookbackOutcome::kProceed;
    }

    // A coordinated transaction's commit entry always carries the transaction's commit timestamp
    // (required for prepared commits); it is the stable lower bound on the oplog timestamps of the
    // transaction's commit entries and therefore the lookback floor.
    tassert(13878251,
            "accounting control event is missing its commit timestamp",
            controlEvent.commitTimestamp.has_value());
    const Timestamp floor = *controlEvent.commitTimestamp;

    // A record at or after the resume point is live; a record below it is history.
    const bool recordIsLive = controlEvent.clusterTime >= _resumePoint;

    // Test-only fail point: force the backfill kickback on a live record, even when no lookback is
    // otherwise needed.
    if (recordIsLive && MONGO_unlikely(changeStreamEndOfTransactionForceBackfill.shouldFail())) {
        _raiseBackfillRequired(floor, raisePosition);
    }

    // The client already consumed the completion named by its resume token, so the earlier
    // participants do not need to be reconstructed from a floor that may no longer be available.
    if (_isAtResumePoint(raisePosition)) {
        return LookbackOutcome::kProceed;
    }

    // All of a transaction's records share its commit floor, a lower bound on its commit entries. A
    // floor at or after the scan start means every entry was scanned, so the transaction completes
    // here and needs no lookback; a floor before the scan start means the participant set can only
    // be reconstructed by looking back to the floor.
    const bool needsLookback = floor < _scannedFrom;
    if (!needsLookback) {
        return LookbackOutcome::kProceed;
    }

    // A lookback only helps a live record. A record below the resume point cannot be the completing
    // record of a live event, and its transaction is reconstructed by the rebuild that its
    // at-or-after-resume record triggers, so skip it rather than track it until the stream closes.
    if (!recordIsLive) {
        _aggregator.dropTransaction(controlEvent.lsid, controlEvent.txnNumber);
        return LookbackOutcome::kSkipUnreconstructible;
    }

    // The record is live and needs a lookback. Refuse it when the lookback lies further behind the
    // resume point than the configured maximum distance. Only the floor decides this, so a record
    // within the distance always drives a lookback, even after another floor was refused: an
    // in-range transaction must not be lost because an unrelated out-of-range one was refused
    // first.
    const auto maxLookbackSeconds =
        pExpCtx->getQueryKnobConfiguration().getChangeStreamEndOfTransactionMaxLookbackSeconds();
    const bool lookbackExceedsMaxDistance = maxLookbackSeconds < std::numeric_limits<int>::max() &&
        (_resumePoint.getSecs() - floor.getSecs()) > static_cast<unsigned>(maxLookbackSeconds);

    if (lookbackExceedsMaxDistance) {
        change_stream::endOfTransactionLookbackDistanceExceeded().add(1);

        const auto& spec = pExpCtx->getChangeStreamSpec();
        if (spec && change_stream::isEndOfTransactionRequired(*spec)) {
            uasserted(ErrorCodes::ChangeStreamFatalError,
                      "The end-of-transaction lookback required to reconstruct a transaction "
                      "exceeds the maximum configured lookback distance "
                      "('changeStreamEndOfTransactionMaxLookbackSeconds'), so the stream cannot "
                      "produce its endOfTransaction event");
        }

        // 'whenAvailable': abandon the transaction and omit its event. Drop any entry already
        // tracked for it: this record is skipped, so the entry can never complete and must not
        // linger until the cursor closes.
        _aggregator.dropTransaction(controlEvent.lsid, controlEvent.txnNumber);
        LOGV2_DEBUG(13878230,
                    1,
                    "Refusing an end-of-transaction lookback that exceeds the maximum configured "
                    "lookback distance; abandoning the transaction",
                    "resumePoint"_attr = _resumePoint,
                    "backfillFloor"_attr = floor,
                    "maxLookbackSeconds"_attr = maxLookbackSeconds);
        return LookbackOutcome::kAbandoned;
    }

    // Within range: kick back so the router rebuilds the stream from 'floor'.
    _raiseBackfillRequired(floor, raisePosition);
}

MONGO_COMPILER_NORETURN void ChangeStreamEndOfTransactionStage::_raiseBackfillRequired(
    Timestamp floor, const Value& raisePosition) {
    // The router catches this kickback outside the pipeline and rebuilds the stream from 'floor'.
    uassertStatusOK(Status(ChangeStreamEndOfTransactionBackfillRequiredInfo(
                               floor, raisePosition.getDocument().toBson()),
                           "End-of-transaction lookback required"));
    MONGO_UNREACHABLE_TASSERT(13878231);
}

boost::optional<Document> ChangeStreamEndOfTransactionStage::_handleAccountingControlEvent(
    const Document& controlEvent) {
    const Value& sortKey = controlEvent.metadata().getSortKey();
    // A scan covering the commit floor can still complete this transaction from the other
    // participants, even when the record at the client's token arrives first.
    const bool isAtResumePoint = _isAtResumePoint(sortKey);
    auto parsed = EndOfTransactionControlEvent::createFromDocument(controlEvent);
    if (_handleRequiredLookback(parsed, sortKey) != LookbackOutcome::kProceed) {
        // The lookback was refused, or the record cannot complete within the current scan: do not
        // track or emit the transaction.
        return boost::none;
    }
    auto synthesized = _aggregator.tryCompleteTransaction(parsed, sortKey);
    if (!synthesized && isAtResumePoint && parsed.commitTimestamp &&
        *parsed.commitTimestamp < _scannedFrom) {
        // The scan did not reach the commit floor, so the other participants will never arrive.
        // Emit the completion from this record so EnsureResumeTokenPresent still verifies the
        // resume point; the placeholder entry from tracking must not linger.
        _aggregator.dropTransaction(parsed.lsid, parsed.txnNumber);
        synthesized = CompletedEndOfTransaction{std::move(parsed), sortKey, {}};
    }

    // Sweep once this record is accounted for: a record that completes an overdue entry has
    // already removed it, so the event is emitted instead of the entry being evicted. The sweep
    // runs before any emission side effect (post-batch resume token advance, emitted counter), so
    // a 'required' stream that fails here does not report an event that is never returned.
    _evictStaleTransactions();

    if (!synthesized) {
        return boost::none;
    }

    // A lookback rebuild re-scans records below the resume point, so a bystander transaction that
    // completed there is tracked and completed even though it was already delivered; do not emit it
    // or advance the post-batch resume token. Such a record cannot be skipped earlier: it may
    // belong to a live transaction that straddles the resume point. Equal cluster times fall back
    // to full token ordering (see '_isBeforeResumePoint').
    if (synthesized->record.clusterTime < _resumePoint) {
        return boost::none;
    }
    if (synthesized->record.clusterTime == _resumePoint && _resumeToken &&
        _isBeforeResumePoint(synthesized->sortKey)) {
        return boost::none;
    }

    // The synthesized event is a regular, user-visible change event: it carries neither the
    // change-stream control metadata nor the internal accounting metadata. Its resume token is the
    // completing record's token, which is also used as the sort key so the results merger can
    // advance the post-batch resume token to the event's token.
    Document event = synthesized->record.toDocument(
        synthesized->sortKey, _showExpandedEvents, _showCommitTimestamp);

    // Re-apply the user pipeline stages. An event filtered out by the user stages is not emitted
    // and does not advance the post-batch resume token.
    auto userResult = _applyUserPipeline(event);
    if (!userResult) {
        return boost::none;
    }

    // The event survived the user pipeline, so it is emitted: advance the merger's client-visible
    // post-batch resume token to the event's token and count the emitted event.
    _pbrtAdvancer(*userResult);
    change_stream::eventEndOfTransactionEmitted().add(1);
    if (!synthesized->removedShards.empty()) {
        change_stream::endOfTransactionCompletedWithRemovedShards().add(1);
        LOGV2_DEBUG(13963602,
                    1,
                    "Emitting endOfTransaction event without the records of removed shards",
                    "lsid"_attr = synthesized->record.lsid.toBSON(),
                    "txnNumber"_attr = synthesized->record.txnNumber,
                    "maxTs"_attr = synthesized->record.clusterTime,
                    "removedShards"_attr = synthesized->removedShards);
    }
    return userResult;
}

bool ChangeStreamEndOfTransactionStage::_isBeforeResumePoint(const Value& sortKey) const {
    tassert(13878250, "expected a resume point", _resumeToken.has_value());
    // Compare by stream position (ResumeTokenData::compareStreamPosition), not by the raw '_data'
    // encoding, whose token version is ordered before the event identity and must not decide the
    // order at equal cluster times. An endOfTransaction stream uses resume token format 2+ for the
    // client's token and the tokens it generates (SERVER-139443), so the two always share the
    // eventIdentifier layout and the ordering is total; an unsplit token sorts before the client's
    // fragment token and is history too.
    const auto controlToken = ResumeToken::parse(sortKey.getDocument()).getData();
    return (controlToken <=> *_resumeToken) == std::partial_ordering::less;
}

bool ChangeStreamEndOfTransactionStage::_isAtResumePoint(const Value& sortKey) const {
    if (!_resumeToken) {
        // Directly constructed unit tests can omit the resume spec; no record is at a resume point
        // that does not exist.
        return false;
    }
    const auto controlToken = ResumeToken::parse(sortKey.getDocument()).getData();
    // Match by event identifier rather than token version: the client's token and the control
    // event may use different versions, but identify the same transaction completion.
    const auto comparison = controlToken.compareStreamPosition(*_resumeToken);
    return comparison.sameEventIdentifier && controlToken.fragmentNum == _resumeToken->fragmentNum;
}

}  // namespace exec::agg
}  // namespace mongo
