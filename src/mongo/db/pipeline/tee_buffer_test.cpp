// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/pipeline/tee_buffer.h"

#include "mongo/db/exec/agg/mock_stage.h"
#include "mongo/db/exec/document_value/document.h"
#include "mongo/db/exec/document_value/document_value_test_util.h"
#include "mongo/db/pipeline/aggregation_context_fixture.h"
#include "mongo/db/service_context_test_fixture.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/tick_source_mock.h"

#include <deque>


namespace mongo {
namespace {

using TeeBufferTest = AggregationContextFixture;

TEST_F(TeeBufferTest, ShouldRequireAtLeastOneConsumer) {
    ASSERT_THROWS_CODE(
        TeeBuffer::create(getExpCtx()->getOperationContext(), 0), AssertionException, 40309);
}

TEST_F(TeeBufferTest, ShouldRequirePositiveBatchSize) {
    ASSERT_THROWS_CODE(
        TeeBuffer::create(getExpCtx()->getOperationContext(), 1, 0), AssertionException, 40310);
    ASSERT_THROWS_CODE(
        TeeBuffer::create(getExpCtx()->getOperationContext(), 1, -2), AssertionException, 40310);
}

TEST_F(TeeBufferTest, ShouldBeExhaustedIfInputIsExhausted) {
    auto mock = exec::agg::MockStage::createForTest({}, getExpCtx());
    auto teeBuffer = TeeBuffer::create(getExpCtx()->getOperationContext(), 1);
    teeBuffer->setSource(mock.get());

    ASSERT(teeBuffer->getNext(0).isEOF());
    ASSERT(teeBuffer->getNext(0).isEOF());
    ASSERT(teeBuffer->getNext(0).isEOF());
}

TEST_F(TeeBufferTest, ShouldProvideAllResultsWithoutPauseIfTheyFitInOneBatch) {
    std::deque<DocumentSource::GetNextResult> inputs{Document{{"a", 1}}, Document{{"a", 2}}};
    auto mock = exec::agg::MockStage::createForTest(inputs, getExpCtx());
    auto teeBuffer = TeeBuffer::create(getExpCtx()->getOperationContext(), 1);
    teeBuffer->setSource(mock.get());

    auto next = teeBuffer->getNext(0);
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_DOCUMENT_EQ(next.getDocument(), inputs.front().getDocument());

    next = teeBuffer->getNext(0);
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_DOCUMENT_EQ(next.getDocument(), inputs.back().getDocument());

    ASSERT_TRUE(teeBuffer->getNext(0).isEOF());
    ASSERT_TRUE(teeBuffer->getNext(0).isEOF());
}

TEST_F(TeeBufferTest, ShouldProvideAllResultsWithoutPauseIfOnlyOneConsumer) {
    std::deque<DocumentSource::GetNextResult> inputs{Document{{"a", 1}}, Document{{"a", 2}}};
    auto mock = exec::agg::MockStage::createForTest(inputs, getExpCtx());

    const size_t bufferBytes = 1;  // Both docs won't fit in a single batch.
    auto teeBuffer = TeeBuffer::create(getExpCtx()->getOperationContext(), 1, bufferBytes);
    teeBuffer->setSource(mock.get());

    auto next = teeBuffer->getNext(0);
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_DOCUMENT_EQ(next.getDocument(), inputs.front().getDocument());

    next = teeBuffer->getNext(0);
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_DOCUMENT_EQ(next.getDocument(), inputs.back().getDocument());

    ASSERT_TRUE(teeBuffer->getNext(0).isEOF());
    ASSERT_TRUE(teeBuffer->getNext(0).isEOF());
}

TEST_F(TeeBufferTest, ShouldTellConsumerToPauseIfItFinishesBatchBeforeOtherConsumers) {
    std::deque<DocumentSource::GetNextResult> inputs{Document{{"a", 1}}, Document{{"a", 2}}};
    auto mock = exec::agg::MockStage::createForTest(inputs, getExpCtx());

    const size_t nConsumers = 2;
    const size_t bufferBytes = 1;  // Both docs won't fit in a single batch.
    auto teeBuffer = TeeBuffer::create(getExpCtx()->getOperationContext(), nConsumers, bufferBytes);
    teeBuffer->setSource(mock.get());

    auto next0 = teeBuffer->getNext(0);
    ASSERT_TRUE(next0.isAdvanced());
    ASSERT_DOCUMENT_EQ(next0.getDocument(), inputs.front().getDocument());

    ASSERT_TRUE(teeBuffer->getNext(0).isPaused());  // Consumer #1 hasn't seen the first doc yet.
    ASSERT_TRUE(teeBuffer->getNext(0).isPaused());

    auto next1 = teeBuffer->getNext(1);
    ASSERT_TRUE(next1.isAdvanced());
    ASSERT_DOCUMENT_EQ(next1.getDocument(), inputs.front().getDocument());

    // Both consumers should be able to advance now. We'll advance consumer #1.
    next1 = teeBuffer->getNext(1);
    ASSERT_TRUE(next1.isAdvanced());
    ASSERT_DOCUMENT_EQ(next1.getDocument(), inputs.back().getDocument());

    // Consumer #1 should be blocked now. The next input is EOF, but the TeeBuffer didn't get that
    // far, since the first doc filled up the buffer.
    ASSERT_TRUE(teeBuffer->getNext(1).isPaused());
    ASSERT_TRUE(teeBuffer->getNext(1).isPaused());

    // Now exhaust consumer #0.
    next0 = teeBuffer->getNext(0);
    ASSERT_TRUE(next0.isAdvanced());
    ASSERT_DOCUMENT_EQ(next0.getDocument(), inputs.back().getDocument());

    ASSERT_TRUE(teeBuffer->getNext(0).isEOF());
    ASSERT_TRUE(teeBuffer->getNext(0).isEOF());

    // Consumer #1 will now realize it's exhausted.
    ASSERT_TRUE(teeBuffer->getNext(1).isEOF());
    ASSERT_TRUE(teeBuffer->getNext(1).isEOF());
}

TEST_F(TeeBufferTest, ShouldAllowOtherConsumersToAdvanceOnceTrailingConsumerIsDisposed) {
    std::deque<DocumentSource::GetNextResult> inputs{Document{{"a", 1}}, Document{{"a", 2}}};
    auto mock = exec::agg::MockStage::createForTest(inputs, getExpCtx());

    const size_t nConsumers = 2;
    const size_t bufferBytes = 1;  // Both docs won't fit in a single batch.
    auto teeBuffer = TeeBuffer::create(getExpCtx()->getOperationContext(), nConsumers, bufferBytes);
    teeBuffer->setSource(mock.get());

    auto next0 = teeBuffer->getNext(0);
    ASSERT_TRUE(next0.isAdvanced());
    ASSERT_DOCUMENT_EQ(next0.getDocument(), inputs.front().getDocument());

    ASSERT_TRUE(teeBuffer->getNext(0).isPaused());  // Consumer #1 hasn't seen the first doc yet.
    ASSERT_TRUE(teeBuffer->getNext(0).isPaused());

    // Kill consumer #1.
    teeBuffer->dispose(1);

    // Consumer #0 should be able to advance now.
    next0 = teeBuffer->getNext(0);
    ASSERT_TRUE(next0.isAdvanced());
    ASSERT_DOCUMENT_EQ(next0.getDocument(), inputs.back().getDocument());

    ASSERT_TRUE(teeBuffer->getNext(0).isEOF());
    ASSERT_TRUE(teeBuffer->getNext(0).isEOF());
}

class TeeBufferDelinquencyTest : public TeeBufferTest {
public:
    std::unique_ptr<ScopedGlobalServiceContextForTest> makeScopedServiceContext() override {
        return std::make_unique<ScopedGlobalServiceContextForTest>(
            ServiceContext::make(nullptr, nullptr, std::make_unique<TickSourceMock<>>()));
    }

    TickSourceMock<>* ticks() {
        return static_cast<TickSourceMock<>*>(getServiceContext()->getTickSource());
    }
};

TEST_F(TeeBufferDelinquencyTest, BatchReplacementExcludesOnlyClearTime) {
    unittest::ServerParameterGuard interval("overdueInterruptCheckIntervalMillis", 10);
    auto source = exec::agg::MockStage::createForTest({}, getExpCtx());
    source->emplace_back(Document{{"a", 1}});
    source->emplace_back(Document{{"a", 2}});
    auto buffer = TeeBuffer::create(getOpCtx(), 1, 1);
    buffer->setSource(source.get());
    auto first = buffer->getNext(0);
    ASSERT(first.isAdvanced());
    first = DocumentSource::GetNextResult::makeEOF();

    getOpCtx()->trackOverdueInterruptChecks(ticks()->getTicks());
    const auto* stats = getOpCtx()->overdueInterruptCheckStats();
    ticks()->advance(Milliseconds{20});
    const auto before = ticks()->getTicks();
    ticks()->setAdvanceOnRead(Milliseconds{5});
    auto second = buffer->getNext(0);
    ticks()->setAdvanceOnRead(Milliseconds{0});
    ASSERT(second.isAdvanced());
    ASSERT_EQ(second.getDocument()["a"].getInt(), 2);
    ASSERT_EQ(stats->overdueInterruptChecks.loadRelaxed(), 1);
    ASSERT_EQ(stats->overdueAccumulator.loadRelaxed(), Milliseconds{10});
    ASSERT_GT(stats->interruptCheckWindowStartTime, before);
    ASSERT_EQ(stats->interruptCheckWindowStartTime, ticks()->getTicks() - 5);
    std::ignore = getOpCtx()->checkForInterruptNoAssert();
    ASSERT_EQ(stats->overdueInterruptChecks.loadRelaxed(), 1);
    ticks()->advance(Milliseconds{20});
    std::ignore = getOpCtx()->checkForInterruptNoAssert();
    ASSERT_EQ(stats->overdueInterruptChecks.loadRelaxed(), 2);
    ASSERT_EQ(stats->overdueAccumulator.loadRelaxed(), Milliseconds{20});
}

TEST_F(TeeBufferDelinquencyTest, BatchReplacementFreesBeforePropagatingInterrupt) {
    auto source = exec::agg::MockStage::createForTest({}, getExpCtx());
    source->emplace_back(Document{{"a", 1}});
    source->emplace_back(Document{{"a", 2}});
    auto buffer = TeeBuffer::create(getOpCtx(), 1, 1);
    buffer->setSource(source.get());
    auto first = buffer->getNext(0);
    ASSERT(first.isAdvanced());
    first = DocumentSource::GetNextResult::makeEOF();

    getOpCtx()->markKilled(ErrorCodes::Interrupted);
    ASSERT_THROWS_CODE(buffer->getNext(0), DBException, ErrorCodes::Interrupted);
    ASSERT_FALSE(source->isEOF());
    auto newClient = getServiceContext()->getService()->makeClient("tee-after-interrupt");
    auto newOpCtx = newClient->makeOperationContext();
    getExpCtx()->setOperationContext(newOpCtx.get());
    auto second = buffer->getNext(0);
    ASSERT(second.isAdvanced());
    ASSERT_EQ(second.getDocument()["a"].getInt(), 2);
    getExpCtx()->setOperationContext(getOpCtx());
}

TEST_F(TeeBufferDelinquencyTest, LastConsumerDisposalExcludesOnlyClearTime) {
    unittest::ServerParameterGuard interval("overdueInterruptCheckIntervalMillis", 10);
    auto source = exec::agg::MockStage::createForTest({}, getExpCtx());
    source->emplace_back(Document{{"a", 1}});
    auto buffer = TeeBuffer::create(getOpCtx(), 1);
    buffer->setSource(source.get());
    auto first = buffer->getNext(0);
    ASSERT(first.isAdvanced());
    first = DocumentSource::GetNextResult::makeEOF();

    getOpCtx()->trackOverdueInterruptChecks(ticks()->getTicks());
    const auto* stats = getOpCtx()->overdueInterruptCheckStats();
    ticks()->advance(Milliseconds{20});
    const auto before = ticks()->getTicks();
    ticks()->setAdvanceOnRead(Milliseconds{5});
    buffer->dispose(0);
    ticks()->setAdvanceOnRead(Milliseconds{0});
    ASSERT(source->isDisposed);
    ASSERT_EQ(stats->overdueInterruptChecks.loadRelaxed(), 1);
    ASSERT_EQ(stats->overdueAccumulator.loadRelaxed(), Milliseconds{10});
    ASSERT_GT(stats->interruptCheckWindowStartTime, before);
    ASSERT_EQ(stats->interruptCheckWindowStartTime, ticks()->getTicks() - 5);
    std::ignore = getOpCtx()->checkForInterruptNoAssert();
    ASSERT_EQ(stats->overdueInterruptChecks.loadRelaxed(), 1);
    ticks()->advance(Milliseconds{20});
    std::ignore = getOpCtx()->checkForInterruptNoAssert();
    ASSERT_EQ(stats->overdueInterruptChecks.loadRelaxed(), 2);
    ASSERT_EQ(stats->overdueAccumulator.loadRelaxed(), Milliseconds{20});
}

TEST_F(TeeBufferDelinquencyTest, UsesReattachedOperationContextForBatchReplacement) {
    unittest::ServerParameterGuard interval("overdueInterruptCheckIntervalMillis", 10);
    auto expCtx = getExpCtx();
    auto source = exec::agg::MockStage::createForTest({}, expCtx);
    source->emplace_back(Document{{"a", 1}});
    source->emplace_back(Document{{"a", 2}});
    auto buffer = TeeBuffer::create(getOpCtx(), 1, 1);
    buffer->setSource(source.get());
    auto first = buffer->getNext(0);
    ASSERT(first.isAdvanced());
    first = DocumentSource::GetNextResult::makeEOF();

    auto newClient = getServiceContext()->getService()->makeClient("tee-getmore");
    auto newOpCtx = newClient->makeOperationContext();
    expCtx->setOperationContext(newOpCtx.get());
    newOpCtx->trackOverdueInterruptChecks(ticks()->getTicks());
    ticks()->advance(Milliseconds{20});
    auto second = buffer->getNext(0);
    ASSERT(second.isAdvanced());
    ASSERT_EQ(second.getDocument()["a"].getInt(), 2);
    ASSERT_EQ(newOpCtx->overdueInterruptCheckStats()->overdueInterruptChecks.loadRelaxed(), 1);
    expCtx->setOperationContext(getOpCtx());
}
}  // namespace
}  // namespace mongo
