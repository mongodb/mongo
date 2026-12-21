// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/pipeline/document_source_change_stream_handle_topology_change_v2_test_helpers.h"

#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/pipeline/change_stream_helpers.h"
#include "mongo/db/pipeline/document_source_change_stream_handle_topology_change_v2.h"

namespace mongo {
namespace test {
using namespace std::literals::string_view_literals;

const ChangeStreamShardTargeterMock::ReaderContextCallback
    V2StageTestHelpers::kEmptyShardTargeterCallback =
        [](ChangeStreamShardTargeterMock::TimestampOrDocument, ChangeStreamReaderContext&) {
        };

// MockWithUndoStage

MockWithUndoStage::MockWithUndoStage(const boost::intrusive_ptr<ExpressionContext>& expCtx,
                                     std::deque<exec::agg::GetNextResult> results)
    : Stage("DocumentSourceWithUndoMock"sv, expCtx), _queue(std::move(results)) {}

boost::intrusive_ptr<MockWithUndoStage> MockWithUndoStage::createForTest(
    std::deque<exec::agg::GetNextResult> results,
    const boost::intrusive_ptr<ExpressionContext>& expCtx) {
    return make_intrusive<MockWithUndoStage>(expCtx, std::move(results));
}

void MockWithUndoStage::undo() {
    invariant(_undoResult);
    _queue.push_front(std::move(*_undoResult));
    _undoResult.reset();
}

exec::agg::GetNextResult MockWithUndoStage::doGetNext() {
    exec::agg::GetNextResult next = exec::agg::GetNextResult::makeEOF();
    if (!_queue.empty()) {
        next = std::move(_queue.front());
        _queue.pop_front();
    }
    _undoResult = next;
    return next;
}

// CursorManagerMock

CursorManagerMock::CursorManagerMock(
    const ChangeStream& changeStream,
    ChangeStreamReaderBuilder* readerBuilder,
    boost::optional<boost::intrusive_ptr<MockWithUndoStage>> stageForUndo)
    : _changeStream(changeStream), _readerBuilder(readerBuilder), _stageForUndo(stageForUndo) {}

void CursorManagerMock::initialize(const boost::intrusive_ptr<ExpressionContext>& expCtx,
                                   V2Stage* stage,
                                   const ResumeTokenData& resumeTokenData) {
    _resumeToken.emplace(ResumeToken(resumeTokenData));
    if (_changeStream.getReadMode() == ChangeStreamReadMode::kIgnoreRemovedShards) {
        setPromisedSortKeyHighWaterMarkUpperBound(Timestamp());
    }
}

void CursorManagerMock::completeInitialCursorBatch() {
    _initialCursorBatchCompleted = true;
}

void CursorManagerMock::openCursorsOnDataShards(
    const boost::intrusive_ptr<ExpressionContext>& expCtx,
    OperationContext* opCtx,
    Timestamp atClusterTime,
    const stdx::unordered_set<ShardId>& shardIds) {
    if (_throwShardNotFoundExceptionOnDataShardOpen) {
        error_details::throwExceptionForStatus(
            Status(ErrorCodes::ShardNotFound, "shard not found"));
    }
    throwShardNotFoundExceptionIfRequired();
    _lastDataShardOpenAtClusterTime = atClusterTime;
    std::for_each(shardIds.begin(), shardIds.end(), [&](const ShardId& shardId) {
        _currentlyTargetedDataShards.insert(shardId);
    });
}

void CursorManagerMock::openCursorOnConfigServer(
    const boost::intrusive_ptr<ExpressionContext>& expCtx,
    OperationContext* opCtx,
    Timestamp atClusterTime,
    bool opensDataShardsInSameBatch) {
    throwShardNotFoundExceptionIfRequired();
    throwRetryChangeStreamExceptionIfRequired();
    tassert(12013807,
            "expecting no prior call to openCursorOnConfigServer()",
            !_cursorOpenedOnConfigServer);
    _cursorOpenedOnConfigServer = true;
    _opensDataShardsInSameBatchOnConfigServerOpen = opensDataShardsInSameBatch;
    const bool appliesBackfillFloor = !_initialCursorBatchCompleted &&
        (_configCursorOpenedWithBackfillFloor ||
         (_resumeToken && atClusterTime == _resumeToken->getClusterTime()));
    _configServerCursorOpenRecords.push_back({atClusterTime, appliesBackfillFloor});
    if (appliesBackfillFloor) {
        _configCursorOpenedWithBackfillFloor = true;
    }
    if (!opensDataShardsInSameBatch) {
        _openedConfigServerCursor = true;
    }
}

void CursorManagerMock::closeCursorsOnDataShards(const stdx::unordered_set<ShardId>& shardIds) {
    std::for_each(shardIds.begin(), shardIds.end(), [&](const ShardId& shardId) {
        _currentlyTargetedDataShards.erase(shardId);
    });
}

void CursorManagerMock::closeCursorOnConfigServer(OperationContext* opCtx) {
    tassert(12013808,
            "expecting prior call to openCursorOnConfigServer()",
            _cursorOpenedOnConfigServer);
    _cursorOpenedOnConfigServer = false;
}

bool CursorManagerMock::isCursorOnConfigServerOpen() const {
    return _cursorOpenedOnConfigServer;
}

const stdx::unordered_set<ShardId>& CursorManagerMock::getCurrentlyTargetedDataShards() const {
    return _currentlyTargetedDataShards;
}

const ChangeStream& CursorManagerMock::getChangeStream() const {
    return _changeStream;
}

void CursorManagerMock::enableUndoNextMode() {
    _undoNextMode.emplace(true);
}

void CursorManagerMock::disableUndoNextMode() {
    _undoNextMode.emplace(false);
}

void CursorManagerMock::undoGetNext() {
    _undoGetNextCalled = true;
    invariant(_stageForUndo);
    (*_stageForUndo)->undo();
}

void CursorManagerMock::setHighWaterMark(Timestamp highWaterMark) {
    _restoredHighWaterMark.emplace(highWaterMark);
}

void CursorManagerMock::setPromisedSortKeyHighWaterMarkUpperBound(
    boost::optional<Timestamp> upperBound) {
    _promisedSortKeyHighWaterMarkUpperBoundWasSet = true;
    _promisedSortKeyHighWaterMarkUpperBound = std::move(upperBound);
}

Timestamp CursorManagerMock::getTimestampFromCurrentHighWaterMark() const {
    tassert(10657540,
            "expecting high watermark timestamp to be set in test",
            _highWaterMarkTimestamp.has_value());
    return *_highWaterMarkTimestamp;
}

Timestamp CursorManagerMock::getTimestampFromClientHighWaterMark() const {
    return _clientHighWaterMarkTimestamp;
}

void CursorManagerMock::setTimestampForClientHighWaterMark(Timestamp ts) {
    _clientHighWaterMarkTimestamp = ts;
}

bool CursorManagerMock::undoGetNextCalled() const {
    return _undoGetNextCalled;
}

boost::optional<bool> CursorManagerMock::getUndoNextMode() const {
    return _undoNextMode;
}

boost::optional<Timestamp> CursorManagerMock::getRestoredHighWaterMark() const {
    return _restoredHighWaterMark;
}

bool CursorManagerMock::promisedSortKeyHighWaterMarkUpperBoundWasSet() const {
    return _promisedSortKeyHighWaterMarkUpperBoundWasSet;
}

boost::optional<Timestamp> CursorManagerMock::getPromisedSortKeyHighWaterMarkUpperBound() const {
    return _promisedSortKeyHighWaterMarkUpperBound;
}

void CursorManagerMock::setTimestampForCurrentHighWaterMark(Timestamp ts) {
    _highWaterMarkTimestamp = ts;
}

bool CursorManagerMock::isInitialized() const {
    return _resumeToken.has_value();
}

ResumeToken CursorManagerMock::getResumeToken() const {
    return *_resumeToken;
}

boost::optional<Timestamp> CursorManagerMock::getLastDataShardOpenAtClusterTime() const {
    return _lastDataShardOpenAtClusterTime;
}

bool CursorManagerMock::cursorOpenedOnConfigServer() const {
    return _cursorOpenedOnConfigServer;
}

bool CursorManagerMock::opensDataShardsInSameBatchOnConfigServerOpen() const {
    return _opensDataShardsInSameBatchOnConfigServerOpen;
}

bool CursorManagerMock::configServerCursorOpenedStandalone() const {
    return _openedConfigServerCursor;
}

bool CursorManagerMock::initialCursorBatchCompleted() const {
    return _initialCursorBatchCompleted;
}

const std::vector<CursorManagerMock::ConfigServerCursorOpenRecord>&
CursorManagerMock::getConfigServerCursorOpenRecords() const {
    return _configServerCursorOpenRecords;
}

void CursorManagerMock::setThrowShardNotFoundExceptions(int value) {
    _throwShardNotFoundExceptions = value;
}

void CursorManagerMock::setThrowShardNotFoundExceptionOnDataShardOpen(bool value) {
    _throwShardNotFoundExceptionOnDataShardOpen = value;
}

void CursorManagerMock::setThrowRetryChangeStreamExceptions(int value) {
    _throwRetryChangeStreamExceptions = value;
}

void CursorManagerMock::throwShardNotFoundExceptionIfRequired() {
    if (_throwShardNotFoundExceptions > 0) {
        _throwShardNotFoundExceptions--;
        error_details::throwExceptionForStatus(
            Status(ErrorCodes::ShardNotFound, "shard not found"));
    }
}

void CursorManagerMock::throwRetryChangeStreamExceptionIfRequired() {
    if (_throwRetryChangeStreamExceptions > 0) {
        _throwRetryChangeStreamExceptions--;
        error_details::throwExceptionForStatus(
            Status(ErrorCodes::RetryChangeStream, "please retry change stream"));
    }
}

// DeadlineWaiterMock

void DeadlineWaiterMock::waitUntil(OperationContext* opCtx, Date_t deadline) {
    _lastUsedDeadline = deadline;
    if (!_status.isOK()) {
        error_details::throwExceptionForStatus(_status);
    }
}

Date_t DeadlineWaiterMock::getLastUsedDeadline() const {
    return _lastUsedDeadline;
}

void DeadlineWaiterMock::setStatus(Status status) {
    _status = status;
}

// Helper functions used in the tests.
// -----------------------------------

BSONObj buildHighWaterMarkToken(Timestamp ts) {
    return ResumeToken::makeHighWaterMarkToken(ts, /*version=*/1).toDocument().toBson();
}

DocumentSourceChangeStreamSpec buildChangeStreamSpec(Timestamp ts, ChangeStreamReadMode mode) {
    DocumentSourceChangeStreamSpec spec;
    spec.setIgnoreRemovedShards(mode == ChangeStreamReadMode::kIgnoreRemovedShards);
    spec.setResumeAfter(ResumeToken::makeHighWaterMarkToken(ts, /*version=*/1));
    return spec;
}

BSONObj getStageSpec() {
    return BSON(DocumentSourceChangeStreamHandleTopologyChangeV2::kStageName << BSONObj());
}

std::shared_ptr<V2Stage::Parameters> buildParametersForTest(
    const boost::intrusive_ptr<ExpressionContext>& expCtx,
    int minAllocationToShardsPollPeriodSecs,
    ChangeStreamReaderBuilder* changeStreamReaderBuilder,
    DataToShardsAllocationQueryService* dataToShardsAllocationQueryService,
    boost::optional<boost::intrusive_ptr<MockWithUndoStage>> stageForUndo) {
    ChangeStream changeStream = ChangeStream::buildFromExpressionContext(expCtx);
    return std::make_shared<V2Stage::Parameters>(
        changeStream,
        change_stream::resolveResumeTokenFromSpec(expCtx, *expCtx->getChangeStreamSpec()),
        minAllocationToShardsPollPeriodSecs,
        std::make_unique<DeadlineWaiterMock>(),
        std::make_unique<CursorManagerMock>(changeStream, changeStreamReaderBuilder, stageForUndo),
        changeStreamReaderBuilder,
        dataToShardsAllocationQueryService);
}

DataToShardsAllocationQueryServiceMock* getDataToShardsAllocationQueryServiceMock(
    std::shared_ptr<V2Stage::Parameters>& params) {
    return static_cast<DataToShardsAllocationQueryServiceMock*>(
        params->dataToShardsAllocationQueryService);
}

ChangeStreamReaderBuilderMock* getChangeStreamReaderBuilderMock(
    std::shared_ptr<V2Stage::Parameters>& params) {
    return static_cast<ChangeStreamReaderBuilderMock*>(params->changeStreamReaderBuilder);
}

ChangeStreamShardTargeterMock* getChangeStreamShardTargeterMock(
    std::shared_ptr<V2Stage::Parameters>& params) {
    return static_cast<ChangeStreamShardTargeterMock*>(
        getChangeStreamReaderBuilderMock(params)->getShardTargeter());
}

CursorManagerMock* getCursorManagerMock(std::shared_ptr<V2Stage::Parameters>& params) {
    return static_cast<CursorManagerMock*>(params->cursorManager.get());
}

DeadlineWaiterMock* getDeadlineWaiterMock(std::shared_ptr<V2Stage::Parameters>& params) {
    return static_cast<DeadlineWaiterMock*>(params->deadlineWaiter.get());
}

ClockSourceMock* getPreciseClockSource(ServiceContext* serviceContext) {
    return dynamic_cast<ClockSourceMock*>(serviceContext->getPreciseClockSource());
}

}  // namespace test
}  // namespace mongo
