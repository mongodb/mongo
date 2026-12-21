// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/bson/bsonobj.h"
#include "mongo/bson/timestamp.h"
#include "mongo/db/exec/agg/change_stream_handle_topology_change_v2_stage.h"
#include "mongo/db/exec/document_value/document.h"
#include "mongo/db/exec/document_value/value.h"
#include "mongo/db/pipeline/change_stream.h"
#include "mongo/db/pipeline/change_stream_reader_builder_mock.h"
#include "mongo/db/pipeline/change_stream_shard_targeter_mock.h"
#include "mongo/db/pipeline/change_stream_stage_test_fixture.h"
#include "mongo/db/pipeline/data_to_shards_allocation_query_service_mock.h"
#include "mongo/db/pipeline/document_source_change_stream_gen.h"
#include "mongo/db/pipeline/document_source_change_stream_handle_topology_change_v2.h"
#include "mongo/db/pipeline/resume_token.h"
#include "mongo/util/clock_source_mock.h"

#include <deque>
#include <utility>
#include <vector>

#include <boost/optional/optional.hpp>
#include <boost/smart_ptr/intrusive_ptr.hpp>

namespace mongo {
namespace test {

using V2Stage = exec::agg::ChangeStreamHandleTopologyChangeV2Stage;

struct V2StageTestHelpers {
    static const ChangeStreamShardTargeterMock::ReaderContextCallback kEmptyShardTargeterCallback;
    static constexpr int kDefaultMinAllocationToShardsPollPeriodSecs = 1;
};

// Simple mock aggregation stage that supports an "undo" operation. Needed because the
// 'DocumentSourceMock' agg stage does not support undoing of already returned results.
class MockWithUndoStage : public exec::agg::Stage {
public:
    MockWithUndoStage(const boost::intrusive_ptr<ExpressionContext>& expCtx,
                      std::deque<exec::agg::GetNextResult> results);

    static boost::intrusive_ptr<MockWithUndoStage> createForTest(
        std::deque<exec::agg::GetNextResult> results,
        const boost::intrusive_ptr<ExpressionContext>& expCtx);

    void undo();

protected:
    exec::agg::GetNextResult doGetNext() override;

private:
    std::deque<exec::agg::GetNextResult> _queue;
    boost::optional<exec::agg::GetNextResult> _undoResult;
};

class CursorManagerMock : public V2Stage::CursorManager {
public:
    // Records each mock config server cursor open, including whether it used the backfill floor.
    struct ConfigServerCursorOpenRecord {
        Timestamp atClusterTime;
        bool backfillFloorApplied;
    };

    CursorManagerMock(
        const ChangeStream& changeStream,
        ChangeStreamReaderBuilder* readerBuilder,
        boost::optional<boost::intrusive_ptr<MockWithUndoStage>> stageForUndo = boost::none);

    void initialize(const boost::intrusive_ptr<ExpressionContext>& expCtx,
                    V2Stage* stage,
                    const ResumeTokenData& resumeTokenData) override;

    // Mirrors the stage: strict mode completes the initialization batch; ignore-removed-shards mode
    // completes the first successful segment start.
    void completeInitialCursorBatch() override;

    void openCursorsOnDataShards(const boost::intrusive_ptr<ExpressionContext>& expCtx,
                                 OperationContext* opCtx,
                                 Timestamp atClusterTime,
                                 const stdx::unordered_set<ShardId>& shardIds) override;

    void openCursorOnConfigServer(const boost::intrusive_ptr<ExpressionContext>& expCtx,
                                  OperationContext* opCtx,
                                  Timestamp atClusterTime,
                                  bool opensDataShardsInSameBatch) override;

    void closeCursorsOnDataShards(const stdx::unordered_set<ShardId>& shardIds) override;

    void closeCursorOnConfigServer(OperationContext* opCtx) override;

    bool isCursorOnConfigServerOpen() const override;

    const stdx::unordered_set<ShardId>& getCurrentlyTargetedDataShards() const override;

    const ChangeStream& getChangeStream() const override;

    void enableUndoNextMode() override;

    void disableUndoNextMode() override;

    void undoGetNext() override;

    void setHighWaterMark(Timestamp highWaterMark) override;

    void setPromisedSortKeyHighWaterMarkUpperBound(boost::optional<Timestamp> upperBound) override;

    Timestamp getTimestampFromCurrentHighWaterMark() const override;

    Timestamp getTimestampFromClientHighWaterMark() const override;

    void setTimestampForClientHighWaterMark(Timestamp ts);

    bool undoGetNextCalled() const;

    boost::optional<bool> getUndoNextMode() const;

    boost::optional<Timestamp> getRestoredHighWaterMark() const;

    bool promisedSortKeyHighWaterMarkUpperBoundWasSet() const;

    boost::optional<Timestamp> getPromisedSortKeyHighWaterMarkUpperBound() const;

    void setTimestampForCurrentHighWaterMark(Timestamp ts);

    bool isInitialized() const;

    ResumeToken getResumeToken() const;

    bool cursorOpenedOnConfigServer() const;

    // Returns the 'opensDataShardsInSameBatch' value of the last call to
    // 'openCursorOnConfigServer()'.
    bool opensDataShardsInSameBatchOnConfigServerOpen() const;

    // The 'atClusterTime' of the last call to 'openCursorsOnDataShards()'.
    boost::optional<Timestamp> getLastDataShardOpenAtClusterTime() const;

    // Mirrors the real cursor manager's 'openedConfigServerCursor' state: true while the stream has
    // no initial data shard set because the config server cursor is its only cursor set. Set when
    // the config server cursor opens without data shard cursors in the same batch, and never
    // cleared.
    bool configServerCursorOpenedStandalone() const;

    bool initialCursorBatchCompleted() const;

    const std::vector<ConfigServerCursorOpenRecord>& getConfigServerCursorOpenRecords() const;

    void setThrowShardNotFoundExceptions(int value);

    // If set, any attempt to open a data shard cursor will throw a 'ShardNotFound' exception,
    // leaving the config server cursor open. Unlike 'setThrowShardNotFoundExceptions()', this does
    // not affect opening the config server cursor.
    void setThrowShardNotFoundExceptionOnDataShardOpen(bool value);

    void setThrowRetryChangeStreamExceptions(int value);

private:
    void throwShardNotFoundExceptionIfRequired();

    void throwRetryChangeStreamExceptionIfRequired();

    const ChangeStream _changeStream;
    ChangeStreamReaderBuilder* _readerBuilder;
    stdx::unordered_set<ShardId> _currentlyTargetedDataShards;

    // If set, this many attempts to open a cursor will throw a 'ShardNotFound' exception.
    int _throwShardNotFoundExceptions = 0;

    // If set, this many attempts to open a config server cursor will throw a 'RetryChangeStream'
    // exception.
    int _throwRetryChangeStreamExceptions = 0;

    // The 'atClusterTime' of the last call to 'openCursorsOnDataShards()'.
    boost::optional<Timestamp> _lastDataShardOpenAtClusterTime;

    // Will be set to true if a request was made to open a cursor on the config server.
    bool _cursorOpenedOnConfigServer = false;

    // Records the 'opensDataShardsInSameBatch' value of the last call to
    // 'openCursorOnConfigServer()'.
    bool _opensDataShardsInSameBatchOnConfigServerOpen = false;

    // Mirrors the real cursor manager's 'openedConfigServerCursor' state. Set when a config server
    // cursor was ever opened without data shard cursors in the same batch, and never cleared.
    bool _openedConfigServerCursor = false;

    // Set by 'completeInitialCursorBatch()': after initialization in strict mode, or after the
    // first successful segment start in ignore-removed-shards mode. Later config cursor opens do
    // not inherit the end-of-transaction backfill floor.
    bool _initialCursorBatchCompleted = false;

    // Set when the config server cursor in the initial batch opens with the backfill floor. A retry
    // of that batch can reopen the cursor at a later segment start; the floor must follow it.
    bool _configCursorOpenedWithBackfillFloor = false;

    std::vector<ConfigServerCursorOpenRecord> _configServerCursorOpenRecords;

    // If set, any attempt to open a cursor will throw a 'ShardNotFound' exception.
    bool _throwShardNotFoundException = false;

    // If set, any attempt to open a data shard cursor will throw a 'ShardNotFound' exception,
    // without affecting opening the config server cursor.
    bool _throwShardNotFoundExceptionOnDataShardOpen = false;

    // Will be set to true if 'undoGetNext()' was called.
    bool _undoGetNextCalled = false;

    // Resume token used when initializing the 'CursorManager'.
    boost::optional<ResumeToken> _resumeToken;

    boost::optional<Timestamp> _highWaterMarkTimestamp;

    // The client-visible high water mark; null (no progress) unless a test sets it.
    Timestamp _clientHighWaterMarkTimestamp;

    // Calls to enable/disable undo mode will be recorded here.
    boost::optional<bool> _undoNextMode;

    // The timestamp used in a call to 'setHighWaterMark()' will be recorded here after overfetching
    // in degraded mode.
    boost::optional<Timestamp> _restoredHighWaterMark;

    // Records the last call to 'setPromisedSortKeyHighWaterMarkUpperBound()', if any.
    bool _promisedSortKeyHighWaterMarkUpperBoundWasSet = false;
    boost::optional<Timestamp> _promisedSortKeyHighWaterMarkUpperBound;

    // The aggregation stage that is used as input for the v2 stage. Necessary here so we can
    // perform an "undo" operation it if necessary.
    boost::optional<boost::intrusive_ptr<MockWithUndoStage>> _stageForUndo;
};

class DeadlineWaiterMock : public V2Stage::DeadlineWaiter {
public:
    void waitUntil(OperationContext* opCtx, Date_t deadline) override;

    Date_t getLastUsedDeadline() const;

    void setStatus(Status status);

private:
    Status _status = Status::OK();
    Date_t _lastUsedDeadline;
};

// Helper functions used in the tests.
// -----------------------------------

BSONObj buildHighWaterMarkToken(Timestamp ts);

DocumentSourceChangeStreamSpec buildChangeStreamSpec(Timestamp ts, ChangeStreamReadMode mode);

BSONObj getStageSpec();

std::shared_ptr<V2Stage::Parameters> buildParametersForTest(
    const boost::intrusive_ptr<ExpressionContext>& expCtx,
    int minAllocationToShardsPollPeriodSecs,
    ChangeStreamReaderBuilder* changeStreamReaderBuilder,
    DataToShardsAllocationQueryService* dataToShardsAllocationQueryService,
    boost::optional<boost::intrusive_ptr<MockWithUndoStage>> stageForUndo = boost::none);

DataToShardsAllocationQueryServiceMock* getDataToShardsAllocationQueryServiceMock(
    std::shared_ptr<V2Stage::Parameters>& params);

ChangeStreamReaderBuilderMock* getChangeStreamReaderBuilderMock(
    std::shared_ptr<V2Stage::Parameters>& params);

ChangeStreamShardTargeterMock* getChangeStreamShardTargeterMock(
    std::shared_ptr<V2Stage::Parameters>& params);

CursorManagerMock* getCursorManagerMock(std::shared_ptr<V2Stage::Parameters>& params);

DeadlineWaiterMock* getDeadlineWaiterMock(std::shared_ptr<V2Stage::Parameters>& params);

ClockSourceMock* getPreciseClockSource(ServiceContext* serviceContext);

}  // namespace test
}  // namespace mongo
