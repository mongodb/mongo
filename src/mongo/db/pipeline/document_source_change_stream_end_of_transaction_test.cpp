// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/pipeline/document_source_change_stream_end_of_transaction.h"

#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/dotted_path/dotted_path_support.h"
#include "mongo/bson/timestamp.h"
#include "mongo/config.h"
#include "mongo/db/commands/server_status/server_status_metric.h"
#include "mongo/db/database_name.h"
#include "mongo/db/exec/agg/change_stream_end_of_transaction_stage.h"
#include "mongo/db/exec/agg/exec_pipeline.h"
#include "mongo/db/exec/agg/mock_stage.h"
#include "mongo/db/exec/agg/pipeline_builder.h"
#include "mongo/db/exec/document_value/document.h"
#include "mongo/db/exec/document_value/document_value_test_util.h"
#include "mongo/db/exec/document_value/value.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/pipeline/change_stream.h"
#include "mongo/db/pipeline/change_stream_constants.h"
#include "mongo/db/pipeline/change_stream_end_of_transaction_backfill_required_info.h"
#include "mongo/db/pipeline/change_stream_pipeline_helpers.h"
#include "mongo/db/pipeline/change_stream_reader_builder_mock.h"
#include "mongo/db/pipeline/change_stream_stage_test_fixture.h"
#include "mongo/db/pipeline/data_to_shards_allocation_query_service_mock.h"
#include "mongo/db/pipeline/document_source_change_stream.h"
#include "mongo/db/pipeline/optimization/optimize.h"
#include "mongo/db/pipeline/pipeline.h"
#include "mongo/db/pipeline/pipeline_factory.h"
#include "mongo/db/pipeline/resume_token.h"
#include "mongo/db/pipeline/split_pipeline.h"
#include "mongo/db/query/query_knobs/query_knob_configuration_test_util.h"
#include "mongo/db/query/query_shape/serialization_options.h"
#include "mongo/db/topology/cluster_role.h"
#include "mongo/otel/metrics/metric_names.h"
#include "mongo/otel/metrics/metrics_test_util.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/log_capture.h"
#include "mongo/unittest/log_test.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/tassert_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/clock_source_mock.h"

#include <deque>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <boost/optional/optional.hpp>
#include <boost/smart_ptr/intrusive_ptr.hpp>

namespace mongo {
namespace {

using namespace change_stream_test_helper;
using namespace std::literals::string_view_literals;

using exec::agg::ChangeStreamEndOfTransactionStage;
using exec::agg::EndOfTransactionControlEvent;
using exec::agg::EndOfTransactionScopes;
using exec::agg::GetNextResult;
using exec::agg::MockStage;
using exec::agg::resetEvictionLogSeveritySuppressors_forTest;

using ChangeStreamStageTestDeathTest = ChangeStreamStageTest;

constexpr std::string_view kStageName = DocumentSourceChangeStreamEndOfTransaction::kStageName;

Document makeResumeTokenForControlEvent(Timestamp ts) {
    return makeResumeTokenWithEventId(ts, testUuid(), Value(Document(BSON("txnNumber" << 7LL))));
}

Document makeControlEvent(const Document& fields,
                          DocumentMetadataFields::ChangeStreamControlEventType type,
                          boost::optional<Value> sortKey = boost::none) {
    MutableDocument doc(fields);
    doc.metadata().setChangeStreamControlEvent(type);
    // A synthesized event inherits the control event's resume token as its sort key, which the
    // results merger uses to advance the client-visible post-batch resume token.
    if (sortKey) {
        doc.metadata().setSortKey(*sortKey, /*isSingleElementKey=*/true);
    }
    return doc.freeze();
}

Document makeAccountingControlEvent(const BSONObj& lsid,
                                    std::string_view shardId,
                                    Timestamp ts,
                                    long long txnNumber = 7,
                                    boost::optional<Timestamp> commitTimestamp = boost::none) {
    const BSONObj scopes =
        BSON("shardId" << shardId << "collectionParticipants"
                       << BSON("unittests.change_stream" << BSON_ARRAY(0 << 1))
                       << "databaseParticipants" << BSON("unittests" << BSON_ARRAY(0 << 1))
                       << "clusterParticipants" << BSON_ARRAY("shardA" << "shardB"));
    const Document resumeToken = makeResumeTokenForControlEvent(ts);
    BSONObjBuilder event;
    event.append("_id", resumeToken.toBson());
    event.append("operationType", DocumentSourceChangeStream::kEndOfTransactionOpType);
    event.append("clusterTime", ts);
    event.append("wallTime", Date_t());
    // A coordinated transaction's commit entry always carries its commit timestamp; default it to
    // the record's cluster time so the helper mirrors the production shape.
    event.append("commitTimestamp", commitTimestamp.value_or(ts));
    event.append("lsid", lsid);
    event.append("txnNumber", txnNumber);
    event.append("endOfTransactionScopes", scopes);
    return makeControlEvent(Document(event.obj()),
                            DocumentMetadataFields::ChangeStreamControlEventType::kAccounting,
                            Value(resumeToken));
}

// Builds an accounting control event whose token is 'resumeToken' and whose cluster time matches
// it. An explicit commit timestamp models a floor earlier than the record, as in a resumed stream.
Document makeAccountingControlEventWithResumeToken(
    const BSONObj& lsid,
    std::string_view shardId,
    const Document& resumeToken,
    boost::optional<Timestamp> commitTimestamp = boost::none,
    long long txnNumber = 7) {
    const Timestamp ts = ResumeToken::parse(resumeToken).getClusterTime();
    const BSONObj scopes =
        BSON("shardId" << shardId << "collectionParticipants"
                       << BSON("unittests.change_stream" << BSON_ARRAY(0 << 1))
                       << "databaseParticipants" << BSON("unittests" << BSON_ARRAY(0 << 1))
                       << "clusterParticipants" << BSON_ARRAY("shardA" << "shardB"));
    BSONObjBuilder event;
    event.append("_id", resumeToken.toBson());
    event.append("operationType", DocumentSourceChangeStream::kEndOfTransactionOpType);
    event.append("clusterTime", ts);
    event.append("wallTime", Date_t());
    event.append("commitTimestamp", commitTimestamp.value_or(ts));
    event.append("lsid", lsid);
    event.append("txnNumber", txnNumber);
    event.append("endOfTransactionScopes", scopes);
    return makeControlEvent(Document(event.obj()),
                            DocumentMetadataFields::ChangeStreamControlEventType::kAccounting,
                            Value(resumeToken));
}

// Builds an accounting control event that carries an explicit cross-shard commit timestamp (the
// lookback floor).
Document makeAccountingControlEventWithCommitTimestamp(const BSONObj& lsid,
                                                       std::string_view shardId,
                                                       Timestamp ts,
                                                       Timestamp commitTimestamp,
                                                       long long txnNumber = 7) {
    const BSONObj scopes =
        BSON("shardId" << shardId << "collectionParticipants"
                       << BSON("unittests.change_stream" << BSON_ARRAY(0 << 1))
                       << "databaseParticipants" << BSON("unittests" << BSON_ARRAY(0 << 1))
                       << "clusterParticipants" << BSON_ARRAY("shardA" << "shardB"));
    const Document resumeToken = makeResumeTokenForControlEvent(ts);
    const BSONObj event =
        BSON("_id" << resumeToken.toBson() << "operationType"
                   << DocumentSourceChangeStream::kEndOfTransactionOpType << "clusterTime" << ts
                   << "wallTime" << Date_t() << "lsid" << lsid << "txnNumber" << txnNumber
                   << "commitTimestamp" << commitTimestamp << "endOfTransactionScopes" << scopes);
    return makeControlEvent(Document(event),
                            DocumentMetadataFields::ChangeStreamControlEventType::kAccounting,
                            Value(resumeToken));
}

// Builds an accounting control event whose watched collection is written by every shard in
// 'clusterParticipants', reported by 'shardId'. Used to grow a tracked entry without completing it.
Document makeAccountingControlEventForShards(const BSONObj& lsid,
                                             std::string_view shardId,
                                             Timestamp ts,
                                             const std::vector<std::string>& clusterParticipants) {
    BSONArrayBuilder indexBuilder;
    for (size_t i = 0; i < clusterParticipants.size(); ++i) {
        indexBuilder.append(static_cast<int>(i));
    }
    const BSONArray indexes = indexBuilder.arr();
    BSONArrayBuilder clusterBuilder;
    for (const auto& participant : clusterParticipants) {
        clusterBuilder.append(participant);
    }
    const BSONArray cluster = clusterBuilder.arr();
    const BSONObj scopes =
        BSON("shardId" << shardId << "collectionParticipants"
                       << BSON("unittests.change_stream" << indexes) << "databaseParticipants"
                       << BSON("unittests" << indexes) << "clusterParticipants" << cluster);
    const Document resumeToken = makeResumeTokenForControlEvent(ts);
    BSONObjBuilder event;
    event.append("_id", resumeToken.toBson());
    event.append("operationType", DocumentSourceChangeStream::kEndOfTransactionOpType);
    event.append("clusterTime", ts);
    event.append("wallTime", Date_t());
    event.append("commitTimestamp", ts);
    event.append("lsid", lsid);
    event.append("txnNumber", 7LL);
    event.append("endOfTransactionScopes", scopes);
    return makeControlEvent(Document(event.obj()),
                            DocumentMetadataFields::ChangeStreamControlEventType::kAccounting,
                            Value(resumeToken));
}

// Builds an accounting control event whose metadata references a collection other than the watched
// one, so the record is irrelevant to the stream.
Document makeAccountingControlEventForUnwatchedScope(
    const BSONObj& lsid,
    std::string_view shardId,
    Timestamp ts,
    long long txnNumber = 7,
    boost::optional<Timestamp> commitTimestamp = boost::none) {
    const BSONObj scopes =
        BSON("shardId" << shardId << "collectionParticipants"
                       << BSON("someotherdb.someothercoll" << BSON_ARRAY(0 << 1))
                       << "clusterParticipants" << BSON_ARRAY("shardA" << "shardB"));
    const Document resumeToken = makeResumeTokenForControlEvent(ts);
    BSONObjBuilder event;
    event.append("_id", resumeToken.toBson());
    event.append("operationType", DocumentSourceChangeStream::kEndOfTransactionOpType);
    event.append("clusterTime", ts);
    event.append("wallTime", Date_t());
    if (commitTimestamp) {
        event.append("commitTimestamp", *commitTimestamp);
    }
    event.append("lsid", lsid);
    event.append("txnNumber", txnNumber);
    event.append("endOfTransactionScopes", scopes);
    return makeControlEvent(Document(event.obj()),
                            DocumentMetadataFields::ChangeStreamControlEventType::kAccounting,
                            Value(resumeToken));
}

// Builds an accounting control event for a transaction that wrote the watched collection only on
// 'shardA' and a different collection on 'shardB'. The metadata names the watched scope, but the
// reporting shard is not one of its participants. A shard withholds such a record, so the event is
// constructed directly to exercise the router's defensive guard against it.
Document makeAccountingControlEventWatchedScopeOnShardA(
    const BSONObj& lsid,
    std::string_view shardId,
    Timestamp ts,
    long long txnNumber = 7,
    boost::optional<Timestamp> commitTimestamp = boost::none) {
    const BSONObj scopes =
        BSON("shardId" << shardId << "collectionParticipants"
                       << BSON("unittests.change_stream" << BSON_ARRAY(0) << "otherdb.othercoll"
                                                         << BSON_ARRAY(1))
                       << "clusterParticipants" << BSON_ARRAY("shardA" << "shardB"));
    const Document resumeToken = makeResumeTokenForControlEvent(ts);
    BSONObjBuilder event;
    event.append("_id", resumeToken.toBson());
    event.append("operationType", DocumentSourceChangeStream::kEndOfTransactionOpType);
    event.append("clusterTime", ts);
    event.append("wallTime", Date_t());
    event.append("commitTimestamp", commitTimestamp.value_or(ts));
    event.append("lsid", lsid);
    event.append("txnNumber", txnNumber);
    event.append("endOfTransactionScopes", scopes);
    return makeControlEvent(Document(event.obj()),
                            DocumentMetadataFields::ChangeStreamControlEventType::kAccounting,
                            Value(resumeToken));
}

boost::intrusive_ptr<ChangeStreamEndOfTransactionStage> makeStage(
    const boost::intrusive_ptr<ExpressionContext>& expCtx) {
    return make_intrusive<ChangeStreamEndOfTransactionStage>(kStageName, expCtx, nullptr);
}

// Creates a mock source stage seeded with 'inputs' and attaches it as the source of 'stage'. The
// returned stage must be kept alive for the duration of the test.
boost::intrusive_ptr<MockStage> setSource(
    std::deque<GetNextResult> inputs,
    const boost::intrusive_ptr<ExpressionContext>& expCtx,
    const boost::intrusive_ptr<ChangeStreamEndOfTransactionStage>& stage) {
    auto mock = MockStage::createForTest(std::move(inputs), expCtx);
    MockStage::setSource_forTest(stage, mock.get());
    return mock;
}

// Replaces the production post-batch resume token advancer with a no-op. The production advancer
// requires the topology-change stage as the source, but tests attach a mock source and do not
// exercise the merger's token.
// The merge position provider is replaced too, with one that never advances, so that the eviction
// sweep never fires unless a test installs its own provider.
void disablePbrtAdvancer(const boost::intrusive_ptr<ChangeStreamEndOfTransactionStage>& stage) {
    stage->setPbrtAdvancer_forTest([](const Document&) {});
    stage->setMergePositionProvider_forTest([] { return Timestamp(); });
}

bool pipelineContainsStage(const Pipeline& pipeline, std::string_view stageName) {
    for (const auto& stage : pipeline.getSources()) {
        if (stage->getSourceName() == stageName) {
            return true;
        }
    }
    return false;
}

void assertStageImmediatelyFollows(const Pipeline& pipeline,
                                   std::string_view predecessor,
                                   std::string_view successor) {
    const auto& sources = pipeline.getSources();
    for (auto it = sources.cbegin(); it != sources.cend(); ++it) {
        if ((*it)->getSourceName() != predecessor) {
            continue;
        }
        auto next = std::next(it);
        ASSERT_TRUE(next != sources.cend()) << "no stage follows '" << predecessor << "'";
        ASSERT_EQ((*next)->getSourceName(), successor);
        return;
    }
    FAIL("predecessor stage not found in pipeline");
}

// Returns the end-of-transaction synthesis stage in 'pipeline', or nullptr if there is none.
DocumentSourceChangeStreamEndOfTransaction* findEndOfTransactionDS(const Pipeline& pipeline) {
    for (const auto& stage : pipeline.getSources()) {
        if (auto* ds = dynamic_cast<DocumentSourceChangeStreamEndOfTransaction*>(stage.get())) {
            return ds;
        }
    }
    return nullptr;
}

// Builds a user sub-pipeline from the given raw stages.
std::shared_ptr<Pipeline> makeUserPipeline(const boost::intrusive_ptr<ExpressionContext>& expCtx,
                                           const std::vector<BSONObj>& rawStages) {
    return pipeline_factory::makePipeline(rawStages, expCtx, pipeline_factory::kOptionsMinimal);
}

// Overrides the change stream spec's 'showEndOfTransaction' mode on 'expCtx'.
void setShowEndOfTransaction(const boost::intrusive_ptr<ExpressionContext>& expCtx,
                             ShowEndOfTransactionModeEnum mode) {
    auto spec = expCtx->getChangeStreamSpec();
    ASSERT_TRUE(spec);
    spec->setShowEndOfTransaction(mode);
    expCtx->setChangeStreamSpec(spec);
}

// Overrides the change stream spec's 'showExpandedEvents' flag on 'expCtx'.
void setShowExpandedEvents(const boost::intrusive_ptr<ExpressionContext>& expCtx,
                           bool showExpandedEvents) {
    auto spec = expCtx->getChangeStreamSpec();
    ASSERT_TRUE(spec);
    spec->setShowExpandedEvents(showExpandedEvents);
    expCtx->setChangeStreamSpec(spec);
}

// Overrides the change stream spec's 'showCommitTimestamp' flag on 'expCtx'.
void setShowCommitTimestamp(const boost::intrusive_ptr<ExpressionContext>& expCtx,
                            bool showCommitTimestamp) {
    auto spec = expCtx->getChangeStreamSpec();
    ASSERT_TRUE(spec);
    spec->setShowCommitTimestamp(showCommitTimestamp);
    expCtx->setChangeStreamSpec(spec);
}

// Splits the pipeline and populates the synthesis stage's user sub-pipeline, mirroring what the
// mongos planner does after a split.
sharded_agg_helpers::SplitPipeline splitPipelineForTest(std::unique_ptr<Pipeline> pipeline) {
    auto split = sharded_agg_helpers::SplitPipeline::split(std::move(pipeline));
    change_stream::pipeline_helpers::setEndOfTransactionUserPipeline(*split.shardsPipeline,
                                                                     *split.mergePipeline);
    return split;
}

// The collection namespace the input change events belong to. The change stream's scope
// (collection/database/cluster) is expressed by the namespace on the ExpressionContext, not by the
// event namespace, so a single event namespace works for every scope.
const NamespaceString kEventNss =
    NamespaceString::createNamespaceString_forTest(boost::none, "unittests.change_stream");

NamespaceString changeStreamNamespaceForScope(ChangeStreamType scope) {
    switch (scope) {
        case ChangeStreamType::kCollection:
            return kEventNss;
        case ChangeStreamType::kDatabase:
            return NamespaceString::makeCollectionlessAggregateNSS(
                DatabaseName::createDatabaseName_forTest(boost::none, kEventNss.db_forTest()));
        case ChangeStreamType::kAllDatabases:
            return NamespaceString::makeCollectionlessAggregateNSS(DatabaseName::kAdmin);
    }
    MONGO_UNREACHABLE;
}

// Builds a user-visible change event (insert/update/delete) belonging to a transaction, in the
// shape the shards deliver to the router after transformation.
Document makeChangeEvent(std::string_view opType,
                         const LogicalSessionFromClient& lsid,
                         long long txnNumber,
                         Timestamp ts,
                         BSONObj documentKey = BSON("_id" << 1)) {
    return Document(BSON("_id" << BSON("_data" << "resume-token") << "operationType" << opType
                               << "clusterTime" << ts << "wallTime" << Date_t() << "ns"
                               << BSON("db" << kEventNss.db_forTest() << "coll" << kEventNss.coll())
                               << "documentKey" << documentKey << "lsid" << lsid.toBSON()
                               << "txnNumber" << txnNumber));
}

// Builds an 'endOfTransaction' accounting control event emitted by 'shardId', in the shape the
// shards deliver to the router. The 'endOfTransactionScopes' metadata carries the participants for
// the watched scope, so the router knows when the transaction is complete for that scope.
Document makeEndOfTransactionControlEvent(ChangeStreamType scope,
                                          std::string_view shardId,
                                          const LogicalSessionFromClient& lsid,
                                          long long txnNumber,
                                          Timestamp ts) {
    BSONObjBuilder scopes;
    scopes.append("shardId", shardId);
    // The collection and database participants refer to shards by their index here.
    scopes.append("clusterParticipants", BSON_ARRAY("shardA" << "shardB"));
    switch (scope) {
        case ChangeStreamType::kCollection:
            scopes.append("collectionParticipants",
                          BSON(kEventNss.ns_forTest() << BSON_ARRAY(0 << 1)));
            break;
        case ChangeStreamType::kDatabase:
            scopes.append("databaseParticipants",
                          BSON(kEventNss.db_forTest() << BSON_ARRAY(0 << 1)));
            break;
        case ChangeStreamType::kAllDatabases:
            break;
    }

    const Document resumeToken = makeResumeTokenForControlEvent(ts);
    const BSONObj event =
        BSON("_id" << resumeToken.toBson() << "operationType"
                   << DocumentSourceChangeStream::kEndOfTransactionOpType << "clusterTime" << ts
                   << "wallTime" << Date_t() << "commitTimestamp" << ts << "lsid" << lsid.toBSON()
                   << "txnNumber" << txnNumber << "endOfTransactionScopes" << scopes.obj());
    return makeControlEvent(Document(event),
                            DocumentMetadataFields::ChangeStreamControlEventType::kAccounting,
                            Value(resumeToken));
}

// Builds the input stream for one transaction: an insert, update and delete event, followed by the
// 'endOfTransaction' control events from each of the two participant shards.
std::deque<GetNextResult> makeTransactionInputs(ChangeStreamType scope,
                                                const LogicalSessionFromClient& lsid,
                                                long long txnNumber) {
    std::deque<GetNextResult> inputs;
    inputs.push_back(makeChangeEvent("insert", lsid, txnNumber, Timestamp(100, 1)));
    inputs.push_back(makeChangeEvent("update", lsid, txnNumber, Timestamp(100, 2)));
    inputs.push_back(makeChangeEvent("delete", lsid, txnNumber, Timestamp(100, 3)));
    // The accounting control events are delivered after the transaction's change events, one per
    // participant shard, in ascending timestamp order.
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeEndOfTransactionControlEvent(scope, "shardA", lsid, txnNumber, Timestamp(100, 4))));
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeEndOfTransactionControlEvent(scope, "shardB", lsid, txnNumber, Timestamp(100, 5))));
    return inputs;
}

// Returns the end-of-transaction synthesis stage in 'pipeline', or nullptr if there is none.
ChangeStreamEndOfTransactionStage* findEndOfTransactionExecStage(exec::agg::Pipeline& pipeline) {
    for (const auto& stage : pipeline.getStages()) {
        if (auto* endOfTransaction =
                dynamic_cast<ChangeStreamEndOfTransactionStage*>(stage.get())) {
            return endOfTransaction;
        }
    }
    return nullptr;
}

// Builds a V2 router change stream pipeline for 'rawPipeline' on 'scope', feeds 'inputs' into the
// end-of-transaction synthesis stage, and returns every document the pipeline emits. The topology
// change stage is bypassed (its source is replaced by 'inputs'): it only performs shard targeting,
// which is irrelevant to end-of-transaction synthesis.
std::vector<Document> runEndOfTransactionStream(
    const boost::intrusive_ptr<ExpressionContext>& expCtx,
    ChangeStreamType scope,
    const std::vector<BSONObj>& rawPipeline,
    std::deque<GetNextResult> inputs) {
    unittest::ServerParameterGuard synthesisFlagEnabler(
        "featureFlagEndOfTransactionChangeEventSynthesis", true);
    unittest::ServerParameterGuard preciseShardTargetingEnabler(
        "featureFlagChangeStreamPreciseShardTargeting", true);
    unittest::ServerParameterGuard changeStreamReaderV2Enabler("featureFlagChangeStreamReaderV2",
                                                               true);
    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;
    ScopedChangeStreamReaderBuilderMock readerBuilder(
        std::make_unique<ChangeStreamReaderBuilderMock>());

    expCtx->setNamespaceString(changeStreamNamespaceForScope(scope));
    expCtx->setInRouter(true);

    auto pipeline =
        pipeline_factory::makePipeline(rawPipeline, expCtx, pipeline_factory::kOptionsMinimal);
    pipeline_optimization::optimizePipeline(*pipeline);

    auto split = splitPipelineForTest(std::move(pipeline));

    auto execPipeline = exec::agg::buildPipeline(split.mergePipeline->freeze());
    auto* endOfTransactionStage = findEndOfTransactionExecStage(*execPipeline);
    tassert(13766909,
            "expected an end-of-transaction stage in the router merge pipeline",
            endOfTransactionStage);

    auto mock = MockStage::createForTest(std::move(inputs), expCtx);
    MockStage::setSource_forTest(endOfTransactionStage, mock.get());
    endOfTransactionStage->setPbrtAdvancer_forTest([](const Document&) {});
    endOfTransactionStage->setMergePositionProvider_forTest([] { return Timestamp(); });

    std::vector<Document> results;
    while (true) {
        auto next = execPipeline->getNextResult();
        if (!next.isAdvanced()) {
            break;
        }
        results.push_back(next.releaseDocument());
    }

    // Dispose the pipeline while 'mock' is still alive: the pipeline's stages hold a raw pointer to
    // it, so it must not be destroyed first.
    execPipeline->dispose();
    return results;
}

}  // namespace

//
// Stage infrastructure: parsing, serialization.
//

TEST_F(ChangeStreamStageTest, EndOfTransactionCreateFromInvalidInput) {
    const BSONObj spec = BSON(kStageName << BSON("foo" << "bar"));
    ASSERT_THROWS_CODE(DocumentSourceChangeStreamEndOfTransaction::createFromBson(
                           spec.firstElement(), getExpCtx()),
                       AssertionException,
                       13766900);
}

TEST_F(ChangeStreamStageTest, EndOfTransactionSerialization) {
    const BSONObj spec = BSON(kStageName << BSONObj());
    auto docSource = DocumentSourceChangeStreamEndOfTransaction::createFromBson(spec.firstElement(),
                                                                                getExpCtx());

    std::vector<Value> serialization;
    docSource->serializeToArray(serialization);

    ASSERT_EQ(serialization.size(), 1UL);
    ASSERT_BSONOBJ_EQ(serialization[0].getDocument().toBson(), BSON(kStageName << BSONObj()));
}

TEST_F(ChangeStreamStageTest, EndOfTransactionEmptyForQueryStats) {
    auto docSource = DocumentSourceChangeStreamEndOfTransaction::create(getExpCtx());

    ASSERT_BSONOBJ_EQ(BSON(kStageName << BSONObj()), docSource->serialize().getDocument().toBson());

    auto opts = query_shape::SerializationOptions{
        .literalPolicy = query_shape::LiteralSerializationPolicy::kToRepresentativeParseableValue};
    ASSERT(docSource->serialize(opts).missing());
}

//
// Control event parsing and serialization.
//

namespace {

// Builds an end-of-transaction accounting control event with every field populated. The
// participants cover the collection, database and cluster scopes of 'kEventNss'.
Document makeFullControlEvent(const LogicalSessionFromClient& lsid, Timestamp clusterTime) {
    const BSONObj scopes =
        BSON("shardId" << "shardA" << "collectionParticipants"
                       << BSON(kEventNss.ns_forTest() << BSON_ARRAY(0 << 1))
                       << "databaseParticipants" << BSON(kEventNss.db_forTest() << BSON_ARRAY(0))
                       << "clusterParticipants" << BSON_ARRAY("shardA" << "shardB" << "shardC"));
    return Document(BSON("_id" << BSON("_data" << "resume-token") << "operationType"
                               << DocumentSourceChangeStream::kEndOfTransactionOpType
                               << "clusterTime" << clusterTime << "wallTime"
                               << Date_t::fromMillisSinceEpoch(42) << "commitTimestamp"
                               << Timestamp(1, 2) << "lsid" << lsid.toBSON() << "txnNumber" << 7LL
                               << "endOfTransactionScopes" << scopes));
}

}  // namespace

TEST_F(ChangeStreamStageTest, EndOfTransactionControlEventParsesEveryField) {
    const auto lsid = testLsid();
    const auto parsed = EndOfTransactionControlEvent::createFromDocument(
        makeFullControlEvent(lsid, Timestamp(100, 5)));

    ASSERT_EQ(parsed.clusterTime, Timestamp(100, 5));
    ASSERT_EQ(parsed.wallTime, Date_t::fromMillisSinceEpoch(42));
    ASSERT_BSONOBJ_EQ(parsed.lsid.toBSON(), lsid.toBSON());
    ASSERT_EQ(parsed.txnNumber, 7LL);
    ASSERT_TRUE(parsed.commitTimestamp);
    ASSERT_EQ(*parsed.commitTimestamp, Timestamp(1, 2));

    ASSERT_EQ(parsed.scopes.shardId, ShardId("shardA"));
    ASSERT_EQ(parsed.scopes.clusterParticipants,
              (std::set<ShardId>{ShardId("shardA"), ShardId("shardB"), ShardId("shardC")}));
    ASSERT_EQ(parsed.scopes.collectionParticipants,
              (std::map<std::string, std::set<ShardId>>{
                  {std::string{kEventNss.ns_forTest()}, {ShardId("shardA"), ShardId("shardB")}}}));
    ASSERT_EQ(parsed.scopes.databaseParticipants,
              (std::map<std::string, std::set<ShardId>>{
                  {std::string{kEventNss.db_forTest()}, {ShardId("shardA")}}}));
}

TEST_F(ChangeStreamStageTest, EndOfTransactionScopesIgnoreInvalidShardIndexes) {
    // Indexes that are not ints, are out of range, or refer to a non-string cluster participant
    // are ignored; a non-string cluster participant still takes up its position.
    const BSONObj scopes =
        BSON("shardId" << "shardA" << "collectionParticipants"
                       << BSON("db.a" << BSON_ARRAY(0 << 1 << 2 << 3 << -1 << "shardA" << 1.0)
                                      << "db.b" << "notAnArray")
                       << "databaseParticipants" << BSON("db" << BSON_ARRAY(2))
                       << "clusterParticipants" << BSON_ARRAY("shardA" << 5 << "shardC"));
    const auto parsed = EndOfTransactionScopes::createFromDocument(Document(scopes));
    ASSERT_EQ(parsed.clusterParticipants,
              (std::set<ShardId>{ShardId("shardA"), ShardId("shardC")}));
    ASSERT_EQ(parsed.collectionParticipants,
              (std::map<std::string, std::set<ShardId>>{
                  {"db.a", {ShardId("shardA"), ShardId("shardC")}}, {"db.b", {}}}));
    ASSERT_EQ(parsed.databaseParticipants,
              (std::map<std::string, std::set<ShardId>>{{"db", {ShardId("shardC")}}}));
}

DEATH_TEST_REGEX_F(ChangeStreamStageTestDeathTest,
                   EndOfTransactionControlEventWithoutAccountingMetadataTasserts,
                   "Tripwire assertion.*13766915") {
    // An accounting control event must carry the 'endOfTransactionScopes' metadata.
    const BSONObj event =
        BSON("_id" << BSON("_data" << "resume-token") << "operationType"
                   << DocumentSourceChangeStream::kEndOfTransactionOpType << "clusterTime"
                   << Timestamp(100, 5) << "wallTime" << Date_t::fromMillisSinceEpoch(42) << "lsid"
                   << testLsid().toBSON() << "txnNumber" << 7LL);
    ASSERT_THROWS_CODE(EndOfTransactionControlEvent::createFromDocument(Document(event)),
                       AssertionException,
                       13766915);
}

TEST_F(ChangeStreamStageTest, EndOfTransactionControlEventWithoutCommitTimestampParses) {
    const auto lsid = testLsid();
    const BSONObj event =
        BSON("_id" << BSON("_data" << "resume-token") << "operationType"
                   << DocumentSourceChangeStream::kEndOfTransactionOpType << "clusterTime"
                   << Timestamp(100, 5) << "wallTime" << Date_t::fromMillisSinceEpoch(42) << "lsid"
                   << lsid.toBSON() << "txnNumber" << 7LL << "endOfTransactionScopes"
                   << BSON("shardId" << "shardA" << "clusterParticipants" << BSON_ARRAY("shardA")));
    const auto parsed = EndOfTransactionControlEvent::createFromDocument(Document(event));
    ASSERT_FALSE(parsed.commitTimestamp);
}

TEST_F(ChangeStreamStageTest, EndOfTransactionControlEventMissingLsidThrows) {
    const BSONObj event =
        BSON("_id" << BSON("_data" << "resume-token") << "operationType"
                   << DocumentSourceChangeStream::kEndOfTransactionOpType << "clusterTime"
                   << Timestamp(100, 5) << "wallTime" << Date_t::fromMillisSinceEpoch(42)
                   << "txnNumber" << 7LL << "endOfTransactionScopes"
                   << BSON("shardId" << "shardA" << "clusterParticipants" << BSON_ARRAY("shardA")));
    ASSERT_THROWS_CODE(EndOfTransactionControlEvent::createFromDocument(Document(event)),
                       AssertionException,
                       13766904);
}

TEST_F(ChangeStreamStageTest, EndOfTransactionScopesMissingShardIdThrows) {
    const BSONObj scopes = BSON("clusterParticipants" << BSON_ARRAY("shardA"));
    ASSERT_THROWS_CODE(
        EndOfTransactionScopes::createFromDocument(Document(scopes)), AssertionException, 13766901);
}

TEST_F(ChangeStreamStageTest, EndOfTransactionControlEventSerializesToUserVisibleEvent) {
    const auto lsid = testLsid();
    const auto parsed = EndOfTransactionControlEvent::createFromDocument(
        makeFullControlEvent(lsid, Timestamp(100, 5)));
    const Value resumeToken{Document(BSON("_data" << "resume-token"))};

    // The serialized form is the user-visible 'endOfTransaction' event: it uses the resume token as
    // both the '_id' and the sort key, keeps the event fields, and omits the internal accounting
    // metadata.
    const Document event =
        parsed.toDocument(resumeToken, /*showExpandedEvents=*/true, /*showCommitTimestamp=*/true);
    ASSERT_BSONOBJ_EQ(event["_id"].getDocument().toBson(), BSON("_data" << "resume-token"));
    ASSERT_VALUE_EQ(event.metadata().getSortKey(), resumeToken);
    ASSERT_EQ(event["operationType"].getStringData(),
              DocumentSourceChangeStream::kEndOfTransactionOpType);
    ASSERT_EQ(event["clusterTime"].getTimestamp(), Timestamp(100, 5));
    ASSERT_EQ(event["wallTime"].getDate(), Date_t::fromMillisSinceEpoch(42));
    ASSERT_EQ(event["commitTimestamp"].getTimestamp(), Timestamp(1, 2));
    ASSERT_BSONOBJ_EQ(event["lsid"].getDocument().toBson(), lsid.toBSON());
    ASSERT_EQ(event["txnNumber"].getLong(), 7LL);
    ASSERT_BSONOBJ_EQ(event["operationDescription"].getDocument().toBson(),
                      BSON("lsid" << lsid.toBSON() << "txnNumber" << 7LL));
    ASSERT(event["endOfTransactionScopes"].missing());
}

TEST_F(ChangeStreamStageTest, EndOfTransactionControlEventHonorsShowCommitTimestamp) {
    // The control event carries a commit timestamp.
    const auto parsed = EndOfTransactionControlEvent::createFromDocument(
        makeFullControlEvent(testLsid(), Timestamp(100, 5)));
    ASSERT_TRUE(parsed.commitTimestamp);
    const Value resumeToken{Document(BSON("_data" << "resume-token"))};

    // Without 'showCommitTimestamp', the synthesized event omits the 'commitTimestamp' field.
    const Document withoutCommitTimestamp =
        parsed.toDocument(resumeToken, /*showExpandedEvents=*/false, /*showCommitTimestamp=*/false);
    ASSERT(withoutCommitTimestamp["commitTimestamp"].missing());

    // With it, the field is present.
    const Document withCommitTimestamp =
        parsed.toDocument(resumeToken, /*showExpandedEvents=*/false, /*showCommitTimestamp=*/true);
    ASSERT_EQ(withCommitTimestamp["commitTimestamp"].getTimestamp(), Timestamp(1, 2));
}

TEST_F(ChangeStreamStageTest, EndOfTransactionControlEventEquality) {
    const auto lsid = testLsid();
    const auto a = EndOfTransactionControlEvent::createFromDocument(
        makeFullControlEvent(lsid, Timestamp(100, 5)));
    const auto b = EndOfTransactionControlEvent::createFromDocument(
        makeFullControlEvent(lsid, Timestamp(100, 5)));
    const auto other = EndOfTransactionControlEvent::createFromDocument(
        makeFullControlEvent(lsid, Timestamp(200, 5)));
    ASSERT_TRUE(a == b);
    ASSERT_FALSE(a == other);
}

//
// Stage behavior.
//

TEST_F(ChangeStreamStageTest, EndOfTransactionPassesThroughNonControlEvents) {
    auto stage = makeStage(getExpCtx());

    std::deque<GetNextResult> inputs;
    inputs.push_back(GetNextResult(Document(BSON("operationType" << "insert" << "x" << 1))));
    inputs.push_back(GetNextResult::makePauseExecution());
    inputs.push_back(GetNextResult::makeEOF());
    auto mock = setSource(std::move(inputs), getExpCtx(), stage);

    auto next = stage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_EQ(next.getDocument()["operationType"].getStringData(), "insert");

    ASSERT_TRUE(stage->getNext().isPaused());
    ASSERT_TRUE(stage->getNext().isEOF());
}

TEST_F(ChangeStreamStageTest, EndOfTransactionUserDocumentWithMatchingOpTypePassesThrough) {
    auto stage = makeStage(getExpCtx());

    // A user document with 'operationType: "endOfTransaction"' is not a control event and must pass
    // through untouched.
    std::deque<GetNextResult> inputs;
    inputs.push_back(GetNextResult(
        Document(BSON("operationType" << DocumentSourceChangeStream::kEndOfTransactionOpType))));
    inputs.push_back(GetNextResult::makeEOF());
    auto mock = setSource(std::move(inputs), getExpCtx(), stage);

    auto next = stage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_EQ(next.getDocument()["operationType"].getStringData(),
              DocumentSourceChangeStream::kEndOfTransactionOpType);
}

DEATH_TEST_REGEX_F(ChangeStreamStageTestDeathTest,
                   EndOfTransactionFailsOnTopologyControlEvent,
                   "Tripwire assertion.*13766906") {
    auto stage = makeStage(getExpCtx());

    std::deque<GetNextResult> inputs;
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeControlEvent(Document(BSON("operationType" << "moveChunk")),
                         DocumentMetadataFields::ChangeStreamControlEventType::kTopology)));
    inputs.push_back(GetNextResult::makeEOF());
    auto mock = setSource(std::move(inputs), getExpCtx(), stage);

    // A topology control event is not an accounting event, so the stage rejects it.
    ASSERT_THROWS_CODE(stage->getNext(), AssertionException, 13766906);
}

DEATH_TEST_REGEX_F(ChangeStreamStageTestDeathTest,
                   EndOfTransactionFailsOnAccountingControlEventWithUnexpectedOpType,
                   "Tripwire assertion.*13766903") {
    auto stage = makeStage(getExpCtx());

    std::deque<GetNextResult> inputs;
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeControlEvent(Document(BSON("operationType" << "insert")),
                         DocumentMetadataFields::ChangeStreamControlEventType::kAccounting)));
    inputs.push_back(GetNextResult::makeEOF());
    auto mock = setSource(std::move(inputs), getExpCtx(), stage);

    // An accounting control event must carry the 'endOfTransaction' operation type.
    ASSERT_THROWS_CODE(stage->getNext(), AssertionException, 13766903);
}

TEST_F(ChangeStreamStageTest, EndOfTransactionAccumulatesAndEmitsOnCompletion) {
    const BSONObj lsid = testLsid().toBSON();
    const Timestamp tsA(100, 1);
    const Timestamp tsB(100, 2);

    std::deque<GetNextResult> inputs;
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEvent(lsid, "shardA", tsA)));
    inputs.push_back(GetNextResult(Document(BSON("operationType" << "insert" << "x" << 1))));
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEvent(lsid, "shardB", tsB)));
    inputs.push_back(GetNextResult::makeEOF());

    auto stage = makeStage(getExpCtx());
    auto mock = setSource(std::move(inputs), getExpCtx(), stage);
    disablePbrtAdvancer(stage);

    // The first accounting record does not complete the transaction, so it is swallowed and the
    // unrelated event passes through.
    auto next = stage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_EQ(next.getDocument()["operationType"].getStringData(), "insert");
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 1UL);

    // The second accounting record completes the transaction, so the synthesized event is emitted
    // in the same getNext() call.
    next = stage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    const Document& emitted = next.getDocument();
    ASSERT_FALSE(emitted.metadata().isChangeStreamControlEvent());
    ASSERT_EQ(emitted["operationType"].getStringData(),
              DocumentSourceChangeStream::kEndOfTransactionOpType);
    ASSERT_EQ(emitted["clusterTime"].getTimestamp(), tsB);
    ASSERT_BSONOBJ_EQ(emitted["_id"].getDocument().toBson(),
                      makeResumeTokenForControlEvent(tsB).toBson());
    ASSERT(emitted["endOfTransactionScopes"].missing());
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 0UL);

    ASSERT_TRUE(stage->getNext().isEOF());
}

TEST_F(ChangeStreamStageTest, EndOfTransactionRaisesBackfillRequiredForLiveRecordBelowResumePoint) {
    // Resume point T0 = (100, 10). A live record at (100, 20) with commit floor (90, 1) precedes
    // the scanned-from point, so the stage must raise the backfill kickback carrying that floor.
    auto expCtx = getExpCtx();
    DocumentSourceChangeStreamSpec spec;
    spec.setStartAtOperationTime(Timestamp(100, 10));
    expCtx->setChangeStreamSpec(spec);

    auto stage = makeStage(expCtx);
    const BSONObj lsid = testLsid().toBSON();
    std::deque<GetNextResult> inputs;
    inputs.push_back(
        GetNextResult::makeAdvancedControlDocument(makeAccountingControlEventWithCommitTimestamp(
            lsid, "shardA", Timestamp(100, 20), Timestamp(90, 1))));
    inputs.push_back(GetNextResult::makeEOF());
    auto mock = setSource(std::move(inputs), expCtx, stage);
    disablePbrtAdvancer(stage);

    try {
        stage->getNext();
        FAIL("expected ChangeStreamEndOfTransactionBackfillRequired");
    } catch (const ExceptionFor<ErrorCodes::ChangeStreamEndOfTransactionBackfillRequired>& ex) {
        auto info = ex.extraInfo<ChangeStreamEndOfTransactionBackfillRequiredInfo>();
        ASSERT(info);
        ASSERT_EQ(info->getBackfillFrom(), Timestamp(90, 1));
        ASSERT_BSONOBJ_EQ(info->getRaisePosition(),
                          makeResumeTokenForControlEvent(Timestamp(100, 20)).toBson());
    }
}

TEST_F(ChangeStreamStageTest, EndOfTransactionNoBackfillRequiredForFloorAtOrAfterResumePoint) {
    // A live record whose commit floor is at or after the resume point does not require a lookback.
    auto expCtx = getExpCtx();
    DocumentSourceChangeStreamSpec spec;
    spec.setStartAtOperationTime(Timestamp(100, 10));
    expCtx->setChangeStreamSpec(spec);

    auto stage = makeStage(expCtx);
    const BSONObj lsid = testLsid().toBSON();
    std::deque<GetNextResult> inputs;
    inputs.push_back(
        GetNextResult::makeAdvancedControlDocument(makeAccountingControlEventWithCommitTimestamp(
            lsid, "shardA", Timestamp(100, 20), Timestamp(100, 10))));
    inputs.push_back(GetNextResult::makeEOF());
    auto mock = setSource(std::move(inputs), expCtx, stage);
    disablePbrtAdvancer(stage);

    // The record is accumulated (transaction incomplete) and swallowed; no kickback is raised.
    ASSERT_TRUE(stage->getNext().isEOF());
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 1UL);
}

TEST_F(ChangeStreamStageTest, EndOfTransactionNoBackfillRequiredForRecordBelowResumePoint) {
    // A record below the resume point cannot be the completing record of a live event, so it must
    // not drive a lookback despite its earlier floor. Its floor (80, 1) precedes the scan start
    // (100, 10), so an earlier record was not scanned and the transaction cannot complete here: it
    // is skipped rather than tracked until the stream closes.
    auto expCtx = getExpCtx();
    DocumentSourceChangeStreamSpec spec;
    spec.setStartAtOperationTime(Timestamp(100, 10));
    expCtx->setChangeStreamSpec(spec);

    auto stage = makeStage(expCtx);
    const BSONObj lsid = testLsid().toBSON();
    std::deque<GetNextResult> inputs;
    inputs.push_back(
        GetNextResult::makeAdvancedControlDocument(makeAccountingControlEventWithCommitTimestamp(
            lsid, "shardA", Timestamp(90, 5), Timestamp(80, 1))));
    inputs.push_back(GetNextResult::makeEOF());
    auto mock = setSource(std::move(inputs), expCtx, stage);
    disablePbrtAdvancer(stage);

    ASSERT_TRUE(stage->getNext().isEOF());
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 0UL);
}

TEST_F(ChangeStreamStageTest, EndOfTransactionSkipsSubResumeRecordBelowScanStart) {
    // The stream scans from the backfill point F = (90, 1). A sub-resume record in [F, T0) whose
    // commit floor (85, 1) precedes F cannot complete within the scan, because its earlier records
    // were not scanned. It must be skipped rather than tracked until the stream closes.
    auto expCtx = getExpCtx();
    DocumentSourceChangeStreamSpec spec;
    spec.setStartAtOperationTime(Timestamp(100, 10));
    spec.setBackfillingStartAtOperationTime(Timestamp(90, 1));
    expCtx->setChangeStreamSpec(spec);

    auto stage = makeStage(expCtx);
    const BSONObj lsid = testLsid().toBSON();
    std::deque<GetNextResult> inputs;
    inputs.push_back(
        GetNextResult::makeAdvancedControlDocument(makeAccountingControlEventWithCommitTimestamp(
            lsid, "shardA", Timestamp(95, 1), Timestamp(85, 1))));
    inputs.push_back(GetNextResult::makeEOF());
    auto mock = setSource(std::move(inputs), expCtx, stage);
    disablePbrtAdvancer(stage);

    ASSERT_TRUE(stage->getNext().isEOF());
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 0UL);
}

TEST_F(ChangeStreamStageTest, EndOfTransactionNoBackfillRequiredAfterRebuild) {
    // After a rebuild the stream scans from the backfill point F = (90, 1); a live record with
    // floor exactly F does not trigger a further lookback.
    auto expCtx = getExpCtx();
    DocumentSourceChangeStreamSpec spec;
    spec.setStartAtOperationTime(Timestamp(100, 10));
    spec.setBackfillingStartAtOperationTime(Timestamp(90, 1));
    expCtx->setChangeStreamSpec(spec);

    auto stage = makeStage(expCtx);
    const BSONObj lsid = testLsid().toBSON();
    std::deque<GetNextResult> inputs;
    inputs.push_back(
        GetNextResult::makeAdvancedControlDocument(makeAccountingControlEventWithCommitTimestamp(
            lsid, "shardA", Timestamp(100, 20), Timestamp(90, 1))));
    inputs.push_back(GetNextResult::makeEOF());
    auto mock = setSource(std::move(inputs), expCtx, stage);
    disablePbrtAdvancer(stage);

    ASSERT_TRUE(stage->getNext().isEOF());
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 1UL);
}

#if defined(MONGO_CONFIG_DEBUG_BUILD)
// A shard withholds records that do not reference the watched scope, so the stage asserts on such a
// record even when its commit floor would otherwise require a lookback.
DEATH_TEST_REGEX_F(ChangeStreamStageTestDeathTest,
                   EndOfTransactionNoBackfillRequiredForUnwatchedScope,
                   "accounting control event does not reference the watched scope") {
    auto expCtx = getExpCtx();
    DocumentSourceChangeStreamSpec spec;
    spec.setStartAtOperationTime(Timestamp(100, 10));
    expCtx->setChangeStreamSpec(spec);

    auto stage = makeStage(expCtx);
    const BSONObj lsid = testLsid().toBSON();
    std::deque<GetNextResult> inputs;
    inputs.push_back(
        GetNextResult::makeAdvancedControlDocument(makeAccountingControlEventForUnwatchedScope(
            lsid, "shardA", Timestamp(100, 20), /*txnNumber=*/7, Timestamp(90, 1))));
    inputs.push_back(GetNextResult::makeEOF());
    auto mock = setSource(std::move(inputs), expCtx, stage);
    disablePbrtAdvancer(stage);

    // The debug assertion fires before the backfill guard can raise a lookback.
    stage->getNext();
}
#else
TEST_F(ChangeStreamStageTest, EndOfTransactionNoBackfillRequiredForUnwatchedScope) {
    // The debug assertion is compiled out, so the unwatched-scope record is swallowed without a
    // kickback or a tracked entry.
    auto expCtx = getExpCtx();
    DocumentSourceChangeStreamSpec spec;
    spec.setStartAtOperationTime(Timestamp(100, 10));
    expCtx->setChangeStreamSpec(spec);

    auto stage = makeStage(expCtx);
    const BSONObj lsid = testLsid().toBSON();
    std::deque<GetNextResult> inputs;
    inputs.push_back(
        GetNextResult::makeAdvancedControlDocument(makeAccountingControlEventForUnwatchedScope(
            lsid, "shardA", Timestamp(100, 20), /*txnNumber=*/7, Timestamp(90, 1))));
    inputs.push_back(GetNextResult::makeEOF());
    auto mock = setSource(std::move(inputs), expCtx, stage);
    disablePbrtAdvancer(stage);

    ASSERT_TRUE(stage->getNext().isEOF());
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 0UL);
}
#endif  // defined(MONGO_CONFIG_DEBUG_BUILD)

TEST_F(ChangeStreamStageTest, EndOfTransactionNoBackfillRequiredForRecordFromNonParticipantShard) {
    // The transaction wrote the watched collection only on 'shardA', so 'shardB''s record is from a
    // non-participant shard and must not drive a lookback despite its earlier commit floor.
    auto expCtx = getExpCtx();
    DocumentSourceChangeStreamSpec spec;
    spec.setStartAtOperationTime(Timestamp(100, 10));
    expCtx->setChangeStreamSpec(spec);

    auto stage = makeStage(expCtx);
    const BSONObj lsid = testLsid().toBSON();
    std::deque<GetNextResult> inputs;
    inputs.push_back(
        GetNextResult::makeAdvancedControlDocument(makeAccountingControlEventWatchedScopeOnShardA(
            lsid, "shardB", Timestamp(100, 20), /*txnNumber=*/7, Timestamp(90, 1))));
    inputs.push_back(GetNextResult::makeEOF());
    auto mock = setSource(std::move(inputs), expCtx, stage);
    disablePbrtAdvancer(stage);

    // The record is swallowed without a kickback and without creating a tracked entry.
    ASSERT_TRUE(stage->getNext().isEOF());
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 0UL);
}

TEST_F(ChangeStreamStageTest,
       EndOfTransactionRefusesOversizedLookbackAndAbandonsForWhenAvailableStream) {
    // A live record at (100, 20) has commit floor (10, 1), 90 seconds behind resume point T0 =
    // (100, 10) and beyond the 30-second maximum, so its lookback is refused and it is abandoned.
    auto expCtx = getExpCtx();
    DocumentSourceChangeStreamSpec spec;
    spec.setStartAtOperationTime(Timestamp(100, 10));
    spec.setShowEndOfTransaction(ShowEndOfTransactionModeEnum::kWhenAvailable);
    expCtx->setChangeStreamSpec(spec);

    QueryKnobGuardForTest lookbackGuard(expCtx->getOperationContext(),
                                        "internalChangeStreamEndOfTransactionMaxLookbackSeconds",
                                        30);

    auto stage = makeStage(expCtx);
    const BSONObj lsid = testLsid().toBSON();
    std::deque<GetNextResult> inputs;
    inputs.push_back(
        GetNextResult::makeAdvancedControlDocument(makeAccountingControlEventWithCommitTimestamp(
            lsid, "shardA", Timestamp(100, 20), Timestamp(10, 1))));
    inputs.push_back(GetNextResult::makeEOF());
    auto mock = setSource(std::move(inputs), expCtx, stage);
    disablePbrtAdvancer(stage);

    ASSERT_TRUE(stage->getNext().isEOF());
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 0UL);
}

TEST_F(ChangeStreamStageTest, EndOfTransactionFailsOnOversizedLookbackForRequiredStream) {
    // The same oversized lookback for a 'required' stream fails it with a fatal, non-resumable
    // error rather than silently omitting the event.
    auto expCtx = getExpCtx();
    DocumentSourceChangeStreamSpec spec;
    spec.setStartAtOperationTime(Timestamp(100, 10));
    spec.setShowEndOfTransaction(ShowEndOfTransactionModeEnum::kRequired);
    expCtx->setChangeStreamSpec(spec);

    QueryKnobGuardForTest lookbackGuard(expCtx->getOperationContext(),
                                        "internalChangeStreamEndOfTransactionMaxLookbackSeconds",
                                        30);

    auto stage = makeStage(expCtx);
    const BSONObj lsid = testLsid().toBSON();
    std::deque<GetNextResult> inputs;
    inputs.push_back(
        GetNextResult::makeAdvancedControlDocument(makeAccountingControlEventWithCommitTimestamp(
            lsid, "shardA", Timestamp(100, 20), Timestamp(10, 1))));
    inputs.push_back(GetNextResult::makeEOF());
    auto mock = setSource(std::move(inputs), expCtx, stage);
    disablePbrtAdvancer(stage);

    otel::metrics::OtelMetricsCapturer capturer;
    const auto refusedBefore = capturer.canReadMetrics()
        ? capturer.readInt64Counter(
              otel::metrics::MetricNames::kChangeStreamEndOfTransactionLookbackDistanceExceeded)
        : 0;

    ASSERT_THROWS_CODE(stage->getNext(), DBException, ErrorCodes::ChangeStreamFatalError);
    // The refusal is counted before the stream fails, so a 'required' stream is observable through
    // the metric as well as through the error.
    if (capturer.canReadMetrics()) {
        ASSERT_EQ(
            capturer.readInt64Counter(
                otel::metrics::MetricNames::kChangeStreamEndOfTransactionLookbackDistanceExceeded),
            refusedBefore + 1);
    }
}

TEST_F(ChangeStreamStageTest, EndOfTransactionRaisesBackfillRequiredWithinMaxLookbackDistance) {
    // A lookback within the configured maximum is honored: the kickback carries the record's commit
    // floor.
    auto expCtx = getExpCtx();
    DocumentSourceChangeStreamSpec spec;
    spec.setStartAtOperationTime(Timestamp(100, 10));
    expCtx->setChangeStreamSpec(spec);

    QueryKnobGuardForTest lookbackGuard(expCtx->getOperationContext(),
                                        "internalChangeStreamEndOfTransactionMaxLookbackSeconds",
                                        30);

    auto stage = makeStage(expCtx);
    const BSONObj lsid = testLsid().toBSON();
    std::deque<GetNextResult> inputs;
    inputs.push_back(
        GetNextResult::makeAdvancedControlDocument(makeAccountingControlEventWithCommitTimestamp(
            lsid, "shardA", Timestamp(100, 20), Timestamp(95, 1))));
    inputs.push_back(GetNextResult::makeEOF());
    auto mock = setSource(std::move(inputs), expCtx, stage);
    disablePbrtAdvancer(stage);

    try {
        stage->getNext();
        FAIL("expected ChangeStreamEndOfTransactionBackfillRequired");
    } catch (const ExceptionFor<ErrorCodes::ChangeStreamEndOfTransactionBackfillRequired>& ex) {
        auto info = ex.extraInfo<ChangeStreamEndOfTransactionBackfillRequiredInfo>();
        ASSERT(info);
        ASSERT_EQ(info->getBackfillFrom(), Timestamp(95, 1));
    }
}

TEST_F(ChangeStreamStageTest, EndOfTransactionRefusesEachOversizedLookback) {
    // Each record whose commit floor is beyond the maximum lookback distance is refused on its own
    // floor, so neither record raises a kickback and neither is tracked.
    auto expCtx = getExpCtx();
    DocumentSourceChangeStreamSpec spec;
    spec.setStartAtOperationTime(Timestamp(100, 10));
    spec.setShowEndOfTransaction(ShowEndOfTransactionModeEnum::kWhenAvailable);
    expCtx->setChangeStreamSpec(spec);

    QueryKnobGuardForTest lookbackGuard(expCtx->getOperationContext(),
                                        "internalChangeStreamEndOfTransactionMaxLookbackSeconds",
                                        30);

    auto stage = makeStage(expCtx);
    const BSONObj lsid = testLsid().toBSON();
    std::deque<GetNextResult> inputs;
    inputs.push_back(
        GetNextResult::makeAdvancedControlDocument(makeAccountingControlEventWithCommitTimestamp(
            lsid, "shardA", Timestamp(100, 20), Timestamp(10, 1))));
    inputs.push_back(
        GetNextResult::makeAdvancedControlDocument(makeAccountingControlEventWithCommitTimestamp(
            lsid, "shardB", Timestamp(100, 30), Timestamp(10, 1))));
    inputs.push_back(GetNextResult::makeEOF());
    auto mock = setSource(std::move(inputs), expCtx, stage);
    disablePbrtAdvancer(stage);

    // Neither record raises a kickback, and neither is tracked.
    ASSERT_TRUE(stage->getNext().isEOF());
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 0UL);
}

TEST_F(ChangeStreamStageTest, EndOfTransactionDropsTrackedTransactionOnRefusedLookback) {
    // When a tracked transaction's live record is refused because its floor is beyond the maximum
    // lookback distance, its entry must be dropped or it lingers until the cursor closes.
    auto expCtx = getExpCtx();
    DocumentSourceChangeStreamSpec spec;
    spec.setStartAtOperationTime(Timestamp(100, 10));
    spec.setShowEndOfTransaction(ShowEndOfTransactionModeEnum::kWhenAvailable);
    expCtx->setChangeStreamSpec(spec);

    QueryKnobGuardForTest lookbackGuard(expCtx->getOperationContext(),
                                        "internalChangeStreamEndOfTransactionMaxLookbackSeconds",
                                        30);

    auto stage = makeStage(expCtx);
    const BSONObj lsid = testLsid().toBSON();
    std::deque<GetNextResult> inputs;
    // An at-or-after-resume-point record tracks the transaction (txnNumber 7): its floor is its
    // cluster time, at or after the scan start, so it is not refused, and 'shardB' is still
    // expected, so the transaction does not complete.
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEvent(lsid, "shardA", Timestamp(100, 15), /*txnNumber=*/7)));
    // A different transaction's live record has an out-of-range floor and is refused, leaving the
    // tracked transaction unaffected.
    inputs.push_back(
        GetNextResult::makeAdvancedControlDocument(makeAccountingControlEventWithCommitTimestamp(
            lsid, "shardA", Timestamp(100, 20), Timestamp(10, 1), /*txnNumber=*/8)));
    // The tracked transaction's live record also has an out-of-range floor, so its lookback is
    // refused; the tracked entry must be dropped.
    inputs.push_back(
        GetNextResult::makeAdvancedControlDocument(makeAccountingControlEventWithCommitTimestamp(
            lsid, "shardB", Timestamp(100, 30), Timestamp(50, 1), /*txnNumber=*/7)));
    inputs.push_back(GetNextResult::makeEOF());
    auto mock = setSource(std::move(inputs), expCtx, stage);
    disablePbrtAdvancer(stage);

    ASSERT_TRUE(stage->getNext().isEOF());
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 0UL);
}

TEST_F(ChangeStreamStageTest, EndOfTransactionRebuildsInRangeLookbackAfterARefusal) {
    // A refused out-of-range lookback must not suppress a later in-range one: the distance check
    // keys on each record's own floor, so a transaction whose floor is within the maximum is still
    // reconstructed even though another transaction's floor was refused first.
    auto expCtx = getExpCtx();
    DocumentSourceChangeStreamSpec spec;
    spec.setStartAtOperationTime(Timestamp(100, 10));
    spec.setShowEndOfTransaction(ShowEndOfTransactionModeEnum::kWhenAvailable);
    expCtx->setChangeStreamSpec(spec);

    QueryKnobGuardForTest lookbackGuard(expCtx->getOperationContext(),
                                        "internalChangeStreamEndOfTransactionMaxLookbackSeconds",
                                        30);

    auto stage = makeStage(expCtx);
    const BSONObj lsid = testLsid().toBSON();
    std::deque<GetNextResult> inputs;
    // A live record whose floor (10, 1) is 90 seconds behind the resume point is refused.
    inputs.push_back(
        GetNextResult::makeAdvancedControlDocument(makeAccountingControlEventWithCommitTimestamp(
            lsid, "shardA", Timestamp(100, 20), Timestamp(10, 1), /*txnNumber=*/7)));
    // A different transaction's live record has a floor (90, 1) within the 30-second maximum and
    // below the scan start (100, 10), so it must still raise the kickback.
    inputs.push_back(
        GetNextResult::makeAdvancedControlDocument(makeAccountingControlEventWithCommitTimestamp(
            lsid, "shardA", Timestamp(100, 30), Timestamp(90, 1), /*txnNumber=*/8)));
    inputs.push_back(GetNextResult::makeEOF());
    auto mock = setSource(std::move(inputs), expCtx, stage);
    disablePbrtAdvancer(stage);

    try {
        stage->getNext();
        FAIL("expected ChangeStreamEndOfTransactionBackfillRequired");
    } catch (const ExceptionFor<ErrorCodes::ChangeStreamEndOfTransactionBackfillRequired>& ex) {
        auto info = ex.extraInfo<ChangeStreamEndOfTransactionBackfillRequiredInfo>();
        ASSERT(info);
        ASSERT_EQ(info->getBackfillFrom(), Timestamp(90, 1));
    }
}

TEST_F(ChangeStreamStageTest, EndOfTransactionOperationDescriptionHonorsShowExpandedEvents) {
    // Runs one transaction to completion with the given 'showExpandedEvents' setting and returns
    // the synthesized event, or boost::none if none was emitted.
    auto synthesizeEvent = [this](bool showExpandedEvents) -> boost::optional<Document> {
        setShowExpandedEvents(getExpCtx(), showExpandedEvents);
        auto stage = makeStage(getExpCtx());

        const BSONObj lsid = testLsid().toBSON();
        std::deque<GetNextResult> inputs;
        inputs.push_back(GetNextResult::makeAdvancedControlDocument(
            makeAccountingControlEvent(lsid, "shardA", Timestamp(100, 1))));
        inputs.push_back(GetNextResult::makeAdvancedControlDocument(
            makeAccountingControlEvent(lsid, "shardB", Timestamp(100, 2))));
        inputs.push_back(GetNextResult::makeEOF());
        auto mock = setSource(std::move(inputs), getExpCtx(), stage);
        disablePbrtAdvancer(stage);

        auto next = stage->getNext();
        if (!next.isAdvanced()) {
            return boost::none;
        }
        return next.getDocument();
    };

    // With 'showExpandedEvents', the synthesized event carries the 'operationDescription' field.
    const auto expanded = synthesizeEvent(true);
    ASSERT_TRUE(expanded);
    ASSERT_BSONOBJ_EQ((*expanded)["operationDescription"].getDocument().toBson(),
                      BSON("lsid" << testLsid().toBSON() << "txnNumber" << 7LL));

    // Without it, the field is absent.
    const auto notExpanded = synthesizeEvent(false);
    ASSERT_TRUE(notExpanded);
    ASSERT((*notExpanded)["operationDescription"].missing());
}

TEST_F(ChangeStreamStageTest, EndOfTransactionCommitTimestampHonorsShowCommitTimestamp) {
    // Runs one transaction to completion with the given 'showCommitTimestamp' setting and returns
    // the synthesized event, or boost::none if none was emitted.
    auto synthesizeEvent = [this](bool showCommitTimestamp) -> boost::optional<Document> {
        setShowCommitTimestamp(getExpCtx(), showCommitTimestamp);
        auto stage = makeStage(getExpCtx());

        const BSONObj lsid = testLsid().toBSON();
        std::deque<GetNextResult> inputs;
        inputs.push_back(GetNextResult::makeAdvancedControlDocument(makeAccountingControlEvent(
            lsid, "shardA", Timestamp(100, 1), /*txnNumber=*/7, Timestamp(200, 5))));
        inputs.push_back(GetNextResult::makeAdvancedControlDocument(makeAccountingControlEvent(
            lsid, "shardB", Timestamp(100, 2), /*txnNumber=*/7, Timestamp(200, 5))));
        inputs.push_back(GetNextResult::makeEOF());
        auto mock = setSource(std::move(inputs), getExpCtx(), stage);
        disablePbrtAdvancer(stage);

        auto next = stage->getNext();
        if (!next.isAdvanced()) {
            return boost::none;
        }
        return next.getDocument();
    };

    // Without 'showCommitTimestamp', the synthesized event omits the 'commitTimestamp' field.
    const auto withoutCommitTimestamp = synthesizeEvent(false);
    ASSERT_TRUE(withoutCommitTimestamp);
    ASSERT((*withoutCommitTimestamp)["commitTimestamp"].missing());

    // With it, the field is present.
    const auto withCommitTimestamp = synthesizeEvent(true);
    ASSERT_TRUE(withCommitTimestamp);
    ASSERT_EQ((*withCommitTimestamp)["commitTimestamp"].getTimestamp(), Timestamp(200, 5));
}

#if defined(MONGO_CONFIG_DEBUG_BUILD)
// An accounting record whose metadata does not reference the watched scope is a defect: the shard
// withholds such records, so the stage asserts on them in debug builds.
DEATH_TEST_REGEX_F(ChangeStreamStageTestDeathTest,
                   EndOfTransactionAssertsOnUnwatchedScope,
                   "accounting control event does not reference the watched scope") {
    auto stage = makeStage(getExpCtx());

    const BSONObj lsid = testLsid().toBSON();
    std::deque<GetNextResult> inputs;
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEventForUnwatchedScope(lsid, "shardA", Timestamp(100, 1))));
    inputs.push_back(GetNextResult::makeEOF());
    auto mock = setSource(std::move(inputs), getExpCtx(), stage);
    disablePbrtAdvancer(stage);

    // The debug assertion fires before the defensive guard can swallow the record.
    stage->getNext();
}
#else
TEST_F(ChangeStreamStageTest, EndOfTransactionIgnoresUnwatchedScope) {
    // In release builds the debug assertion is compiled out, so the defensive guard swallows the
    // record without creating a tracked transaction entry.
    auto stage = makeStage(getExpCtx());

    const BSONObj lsid = testLsid().toBSON();
    std::deque<GetNextResult> inputs;
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEventForUnwatchedScope(lsid, "shardA", Timestamp(100, 1))));
    inputs.push_back(GetNextResult::makeEOF());
    auto mock = setSource(std::move(inputs), getExpCtx(), stage);
    disablePbrtAdvancer(stage);

    ASSERT_TRUE(stage->getNext().isEOF());
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 0UL);
}
#endif  // defined(MONGO_CONFIG_DEBUG_BUILD)

TEST_F(ChangeStreamStageTest, EndOfTransactionIgnoresRecordsFromShardsOutsideWatchedScope) {
    // A transaction wrote the watched collection only on 'shardA' and a different collection on
    // 'shardB'. 'shardB' withholds its record, so this feeds one directly to exercise the router's
    // defensive guard: the record names the watched scope but comes from a shard that is not one of
    // its participants, arrives after 'shardA' completed and erased the transaction, and must be
    // ignored instead of recreating an entry that can never complete.
    const BSONObj lsid = testLsid().toBSON();

    std::deque<GetNextResult> inputs;
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEventWatchedScopeOnShardA(lsid, "shardA", Timestamp(100, 1))));
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEventWatchedScopeOnShardA(lsid, "shardB", Timestamp(100, 2))));
    inputs.push_back(GetNextResult::makeEOF());

    auto stage = makeStage(getExpCtx());
    auto mock = setSource(std::move(inputs), getExpCtx(), stage);
    disablePbrtAdvancer(stage);

    // 'shardA' is the only expected participant, so its record completes the transaction.
    auto next = stage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_EQ(next.getDocument()["operationType"].getStringData(),
              DocumentSourceChangeStream::kEndOfTransactionOpType);
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 0UL);

    // 'shardB' is not an expected participant, so its later record is swallowed without creating an
    // entry, and the stream ends.
    ASSERT_TRUE(stage->getNext().isEOF());
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 0UL);
}

TEST_F(ChangeStreamStageTest, EndOfTransactionRecordFromNonParticipantCreatesNoEntry) {
    // As above, but the non-participant's record arrives before the expected participant's record.
    // It must be ignored without creating a tracked entry.
    const BSONObj lsid = testLsid().toBSON();

    std::deque<GetNextResult> inputs;
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEventWatchedScopeOnShardA(lsid, "shardB", Timestamp(100, 1))));
    inputs.push_back(GetNextResult(Document(BSON("operationType" << "insert" << "x" << 1))));
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEventWatchedScopeOnShardA(lsid, "shardA", Timestamp(100, 2))));
    inputs.push_back(GetNextResult::makeEOF());

    auto stage = makeStage(getExpCtx());
    auto mock = setSource(std::move(inputs), getExpCtx(), stage);
    disablePbrtAdvancer(stage);

    // The non-participant's record is swallowed without creating an entry; the unrelated insert
    // passes through.
    auto next = stage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_EQ(next.getDocument()["operationType"].getStringData(), "insert");
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 0UL);

    // The expected participant's record completes the transaction.
    next = stage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_EQ(next.getDocument()["operationType"].getStringData(),
              DocumentSourceChangeStream::kEndOfTransactionOpType);
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 0UL);
}

TEST_F(ChangeStreamStageTest, EndOfTransactionAdvancesPbrtOnlyWhenEventIsEmitted) {
    const BSONObj lsid = testLsid().toBSON();

    // The batch ends immediately after the second accounting record, which completes the
    // transaction and synthesizes the event.
    std::deque<GetNextResult> inputs;
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEvent(lsid, "shardA", Timestamp(100, 1))));
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEvent(lsid, "shardB", Timestamp(100, 2))));
    inputs.push_back(GetNextResult::makeEOF());

    auto stage = makeStage(getExpCtx());
    auto mock = setSource(std::move(inputs), getExpCtx(), stage);

    std::vector<Document> advancedTokens;
    stage->setPbrtAdvancer_forTest(
        [&advancedTokens](const Document& doc) { advancedTokens.push_back(doc); });
    stage->setMergePositionProvider_forTest([] { return Timestamp(); });

    auto next = stage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_EQ(next.getDocument()["operationType"].getStringData(),
              DocumentSourceChangeStream::kEndOfTransactionOpType);

    // The batch ends immediately after the synthesized event.
    ASSERT_TRUE(stage->getNext().isEOF());

    // The synthesized event was forwarded exactly once, carrying the event's resume token as its
    // sort key, so the merger advances the post-batch resume token to the event rather than to a
    // high-water-mark token derived from the swallowed control event.
    ASSERT_EQ(advancedTokens.size(), 1UL);
    ASSERT_TRUE(advancedTokens[0].metadata().hasSortKey());
    ASSERT_VALUE_EQ(advancedTokens[0].metadata().getSortKey(),
                    next.getDocument().metadata().getSortKey());
    ASSERT_VALUE_EQ(advancedTokens[0]["_id"], next.getDocument()["_id"]);
}

TEST_F(ChangeStreamStageTest, EndOfTransactionDoesNotEmitSynthesizedEventBelowResumePoint) {
    // A lookback rebuild scans from the backfill point F = (90, 1) while the resume point stays
    // T0 = (100, 10). A bystander transaction whose records all lie in [F, T0) is tracked - a
    // sub-resume record may belong to a transaction that straddles T0 - completes below T0, and its
    // synthesized event is not emitted: its token sorts before the resume point, so it was already
    // delivered.
    auto expCtx = getExpCtx();
    DocumentSourceChangeStreamSpec spec;
    spec.setStartAtOperationTime(Timestamp(100, 10));
    spec.setBackfillingStartAtOperationTime(Timestamp(90, 1));
    expCtx->setChangeStreamSpec(spec);

    const BSONObj lsid = testLsid().toBSON();
    std::deque<GetNextResult> inputs;
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEvent(lsid, "shardA", Timestamp(90, 1))));
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEvent(lsid, "shardB", Timestamp(90, 2))));
    inputs.push_back(GetNextResult::makeEOF());

    auto stage = makeStage(expCtx);
    auto mock = setSource(std::move(inputs), expCtx, stage);

    std::vector<Document> advancedTokens;
    stage->setPbrtAdvancer_forTest(
        [&advancedTokens](const Document& doc) { advancedTokens.push_back(doc); });
    stage->setMergePositionProvider_forTest([] { return Timestamp(); });

    // The transaction completed for the watched scope, but no event was emitted and the post-batch
    // resume token was not advanced with the lower token.
    ASSERT_TRUE(stage->getNext().isEOF());
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 0UL);
    ASSERT_EQ(advancedTokens.size(), 0UL);
}

TEST_F(ChangeStreamStageTest, EndOfTransactionEmitsSynthesizedEventAtOrAfterResumePoint) {
    // A transaction whose completing record is at or after the resume point is emitted normally.
    auto expCtx = getExpCtx();
    DocumentSourceChangeStreamSpec spec;
    spec.setStartAtOperationTime(Timestamp(100, 10));
    expCtx->setChangeStreamSpec(spec);

    const BSONObj lsid = testLsid().toBSON();
    std::deque<GetNextResult> inputs;
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEvent(lsid, "shardA", Timestamp(100, 20))));
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEvent(lsid, "shardB", Timestamp(100, 21))));
    inputs.push_back(GetNextResult::makeEOF());

    auto stage = makeStage(expCtx);
    auto mock = setSource(std::move(inputs), expCtx, stage);
    disablePbrtAdvancer(stage);

    auto next = stage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_EQ(next.getDocument()["operationType"].getStringData(),
              DocumentSourceChangeStream::kEndOfTransactionOpType);
    ASSERT_EQ(next.getDocument()["clusterTime"].getTimestamp(), Timestamp(100, 21));
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 0UL);
}

TEST_F(ChangeStreamStageTest,
       EndOfTransactionEmitsSynthesizedEventWhenCompletingRecordIsAtResumePoint) {
    // 'shardB' completes exactly at resume point T0 = (100, 10), which as a high-water-mark token
    // sorts before any real event at the same cluster time, so the event is emitted. The
    // transaction straddles T0: 'shardA's record is below it, so the stream scans from the backfill
    // point F = (90, 1), which is at or before the transaction's commit floor.
    auto expCtx = getExpCtx();
    DocumentSourceChangeStreamSpec spec;
    spec.setStartAtOperationTime(Timestamp(100, 10));
    spec.setBackfillingStartAtOperationTime(Timestamp(90, 1));
    expCtx->setChangeStreamSpec(spec);

    const BSONObj lsid = testLsid().toBSON();
    const Document completingToken = makeResumeTokenWithEventId(
        Timestamp(100, 10), testUuid(), Value(Document(BSON("txnNumber" << 7LL))));
    std::deque<GetNextResult> inputs;
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEvent(lsid, "shardA", Timestamp(90, 1))));
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEventWithResumeToken(lsid, "shardB", completingToken)));
    inputs.push_back(GetNextResult::makeEOF());

    auto stage = makeStage(expCtx);
    auto mock = setSource(std::move(inputs), expCtx, stage);
    disablePbrtAdvancer(stage);

    auto next = stage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_EQ(next.getDocument()["operationType"].getStringData(),
              DocumentSourceChangeStream::kEndOfTransactionOpType);
    ASSERT_EQ(next.getDocument()["clusterTime"].getTimestamp(), Timestamp(100, 10));
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 0UL);
}

TEST_F(ChangeStreamStageTest,
       EndOfTransactionSuppressesCompletionBeforeResumePointAtSameClusterTime) {
    // The client resumed after R, an 'endOfTransaction' token at T0 = (100, 10) for txnNumber 3. A
    // different transaction that completed at the same cluster time T0 but whose records all sort
    // strictly before R was already delivered before the resume point, so its synthesized event
    // must not be emitted again. This is the case a cluster-time-only comparison would miss.
    const Timestamp t0(100, 10);
    const auto lsid = testLsid();

    const Document resumeToken =
        makeResumeTokenWithEventId(t0, testUuid(), Value(Document(BSON("txnNumber" << 3LL))));

    auto expCtx = getExpCtx();
    DocumentSourceChangeStreamSpec spec;
    spec.setResumeAfter(ResumeToken::parse(resumeToken));
    expCtx->setChangeStreamSpec(spec);

    // Both records share T0 and sort before R; the completing record (shardB) carries the larger of
    // the two tokens (txnNumber 2), so the synthesized event still sorts before R.
    const Document shardAToken =
        makeResumeTokenWithEventId(t0, testUuid(), Value(Document(BSON("txnNumber" << 1LL))));
    const Document completingToken =
        makeResumeTokenWithEventId(t0, testUuid(), Value(Document(BSON("txnNumber" << 2LL))));

    std::deque<GetNextResult> inputs;
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEventWithResumeToken(lsid.toBSON(), "shardA", shardAToken)));
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEventWithResumeToken(lsid.toBSON(), "shardB", completingToken)));
    inputs.push_back(GetNextResult::makeEOF());

    auto stage = makeStage(expCtx);
    auto mock = setSource(std::move(inputs), expCtx, stage);

    std::vector<Document> advancedTokens;
    stage->setPbrtAdvancer_forTest(
        [&advancedTokens](const Document& doc) { advancedTokens.push_back(doc); });
    stage->setMergePositionProvider_forTest([] { return Timestamp(); });

    // The transaction completed for the watched scope, but no event was emitted and the post-batch
    // resume token was not advanced with its lower token.
    ASSERT_TRUE(stage->getNext().isEOF());
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 0UL);
    ASSERT_EQ(advancedTokens.size(), 0UL);
}

TEST_F(ChangeStreamStageTest, EndOfTransactionEmitsCompletionAfterResumePointAtSameClusterTime) {
    // The completing record shares the resume point's cluster time but its token (txnNumber 3)
    // sorts after R (txnNumber 2), so it is genuinely new and must be emitted.
    const Timestamp t0(100, 10);
    const auto lsid = testLsid();

    const Document resumeToken =
        makeResumeTokenWithEventId(t0, testUuid(), Value(Document(BSON("txnNumber" << 2LL))));

    auto expCtx = getExpCtx();
    DocumentSourceChangeStreamSpec spec;
    spec.setResumeAfter(ResumeToken::parse(resumeToken));
    expCtx->setChangeStreamSpec(spec);

    const Document completingToken =
        makeResumeTokenWithEventId(t0, testUuid(), Value(Document(BSON("txnNumber" << 3LL))));

    std::deque<GetNextResult> inputs;
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEventWithResumeToken(lsid.toBSON(), "shardA", resumeToken)));
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEventWithResumeToken(lsid.toBSON(), "shardB", completingToken)));
    inputs.push_back(GetNextResult::makeEOF());

    auto stage = makeStage(expCtx);
    auto mock = setSource(std::move(inputs), expCtx, stage);
    disablePbrtAdvancer(stage);

    auto next = stage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_EQ(next.getDocument()["operationType"].getStringData(),
              DocumentSourceChangeStream::kEndOfTransactionOpType);
    ASSERT_EQ(next.getDocument()["clusterTime"].getTimestamp(), t0);
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 0UL);
}

TEST_F(ChangeStreamStageTest, EndOfTransactionEmitsCompletionEqualToResumePointAtSameClusterTime) {
    // A completion whose token equals the client's resume token must still be emitted: the
    // downstream EnsureResumeTokenPresent stage observes it to verify resumability, then swallows
    // the event.
    const Timestamp t0(100, 10);
    const auto lsid = testLsid();

    const Document resumeToken =
        makeResumeTokenWithEventId(t0, testUuid(), Value(Document(BSON("txnNumber" << 2LL))));

    auto expCtx = getExpCtx();
    DocumentSourceChangeStreamSpec spec;
    spec.setResumeAfter(ResumeToken::parse(resumeToken));
    expCtx->setChangeStreamSpec(spec);

    std::deque<GetNextResult> inputs;
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEventWithResumeToken(lsid.toBSON(), "shardA", resumeToken)));
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEventWithResumeToken(lsid.toBSON(), "shardB", resumeToken)));
    inputs.push_back(GetNextResult::makeEOF());

    auto stage = makeStage(expCtx);
    auto mock = setSource(std::move(inputs), expCtx, stage);
    disablePbrtAdvancer(stage);

    auto next = stage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_EQ(next.getDocument()["operationType"].getStringData(),
              DocumentSourceChangeStream::kEndOfTransactionOpType);
    ASSERT_EQ(next.getDocument()["clusterTime"].getTimestamp(), t0);
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 0UL);
}

TEST_F(ChangeStreamStageTest, EndOfTransactionSkipsLookbackForEventAtResumePoint) {
    // An earlier commit floor must not trigger a backfill for the record at the client's token.
    const Timestamp t0(100, 10);
    const Timestamp floor(90, 1);
    const auto lsid = testLsid();

    const Document resumeToken =
        makeResumeTokenWithEventId(t0, testUuid(), Value(Document(BSON("txnNumber" << 2LL))));

    auto expCtx = getExpCtx();
    DocumentSourceChangeStreamSpec spec;
    spec.setResumeAfter(ResumeToken::parse(resumeToken));
    expCtx->setChangeStreamSpec(spec);

    std::deque<GetNextResult> inputs;
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEventWithResumeToken(lsid.toBSON(), "shardA", resumeToken, floor)));
    inputs.push_back(GetNextResult::makeEOF());

    auto stage = makeStage(expCtx);
    auto mock = setSource(std::move(inputs), expCtx, stage);
    disablePbrtAdvancer(stage);

    auto next = stage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_EQ(next.getDocument()["operationType"].getStringData(),
              DocumentSourceChangeStream::kEndOfTransactionOpType);
    ASSERT_EQ(next.getDocument()["clusterTime"].getTimestamp(), t0);
    ASSERT_TRUE(stage->getNext().isEOF());
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 0UL);
}

TEST_F(ChangeStreamStageTest, EndOfTransactionResumeFromOneEotKeepsOtherTransaction) {
    // Resuming from transaction A's EOT token must not suppress transaction B, which commits after
    // the resume point and has no EOT token at resume time.
    const Timestamp aTime(100, 10);
    const Timestamp bFirstTime(100, 20);
    const Timestamp bLastTime(100, 21);
    const BSONObj lsid = testLsid().toBSON();

    const Document aToken =
        makeResumeTokenWithEventId(aTime, testUuid(), Value(Document(BSON("txnNumber" << 1LL))));
    const Document bFirstToken = makeResumeTokenWithEventId(
        bFirstTime, testUuid(), Value(Document(BSON("txnNumber" << 2LL))));
    const Document bLastToken = makeResumeTokenWithEventId(
        bLastTime, testUuid(), Value(Document(BSON("txnNumber" << 2LL))));

    auto expCtx = getExpCtx();
    DocumentSourceChangeStreamSpec spec;
    spec.setResumeAfter(ResumeToken::parse(aToken));
    expCtx->setChangeStreamSpec(spec);

    std::deque<GetNextResult> inputs;
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEventWithResumeToken(lsid, "shardA", aToken, Timestamp(90, 1), 1)));
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEventWithResumeToken(lsid, "shardA", bFirstToken, bFirstTime, 2)));
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEventWithResumeToken(lsid, "shardB", bLastToken, bFirstTime, 2)));
    inputs.push_back(GetNextResult::makeEOF());

    auto stage = makeStage(expCtx);
    auto mock = setSource(std::move(inputs), expCtx, stage);
    disablePbrtAdvancer(stage);

    auto first = stage->getNext();
    ASSERT_TRUE(first.isAdvanced());
    ASSERT_EQ(first.getDocument()["operationType"].getStringData(),
              DocumentSourceChangeStream::kEndOfTransactionOpType);
    ASSERT_EQ(first.getDocument()["clusterTime"].getTimestamp(), aTime);

    auto second = stage->getNext();
    ASSERT_TRUE(second.isAdvanced());
    ASSERT_EQ(second.getDocument()["operationType"].getStringData(),
              DocumentSourceChangeStream::kEndOfTransactionOpType);
    ASSERT_EQ(second.getDocument()["clusterTime"].getTimestamp(), bLastTime);

    ASSERT_TRUE(stage->getNext().isEOF());
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 0UL);
}

TEST_F(ChangeStreamStageTest, EndOfTransactionResumeFromOneEotStillLooksBackForOtherTxn) {
    // A different transaction whose commit floor precedes the resumed EOT token still needs its own
    // lookback when its completing record arrives after the resume point.
    const Timestamp aTime(100, 10);
    const Timestamp bTime(100, 20);
    const Timestamp bFloor(90, 1);
    const BSONObj lsid = testLsid().toBSON();

    const Document aToken =
        makeResumeTokenWithEventId(aTime, testUuid(), Value(Document(BSON("txnNumber" << 1LL))));
    const Document bToken =
        makeResumeTokenWithEventId(bTime, testUuid(), Value(Document(BSON("txnNumber" << 2LL))));

    auto expCtx = getExpCtx();
    DocumentSourceChangeStreamSpec spec;
    spec.setResumeAfter(ResumeToken::parse(aToken));
    expCtx->setChangeStreamSpec(spec);

    std::deque<GetNextResult> inputs;
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEventWithResumeToken(lsid, "shardA", aToken, Timestamp(90, 1), 1)));
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEventWithResumeToken(lsid, "shardB", bToken, bFloor, 2)));
    inputs.push_back(GetNextResult::makeEOF());

    auto stage = makeStage(expCtx);
    auto mock = setSource(std::move(inputs), expCtx, stage);
    disablePbrtAdvancer(stage);

    auto first = stage->getNext();
    ASSERT_TRUE(first.isAdvanced());
    ASSERT_EQ(first.getDocument()["clusterTime"].getTimestamp(), aTime);

    try {
        stage->getNext();
        FAIL("expected a lookback for the other transaction");
    } catch (const ExceptionFor<ErrorCodes::ChangeStreamEndOfTransactionBackfillRequired>& ex) {
        auto info = ex.extraInfo<ChangeStreamEndOfTransactionBackfillRequiredInfo>();
        ASSERT(info);
        ASSERT_EQ(info->getBackfillFrom(), bFloor);
        ASSERT_BSONOBJ_EQ(info->getRaisePosition(), bToken.toBson());
    }
}

TEST_F(ChangeStreamStageTest, EndOfTransactionCoveredRebuildKeepsAggregationState) {
    // A covered rebuild re-scans the record at the client's token before the other participant, so
    // that record must not be synthesized on its own; the later record completes the transaction.
    const Timestamp resumeTs(100, 10);
    const Timestamp laterTs(100, 20);
    const Timestamp floor(90, 1);
    const auto lsid = testLsid();

    const Document resumeToken =
        makeResumeTokenWithEventId(resumeTs, testUuid(), Value(Document(BSON("txnNumber" << 2LL))));
    const Document laterToken =
        makeResumeTokenWithEventId(laterTs, testUuid(), Value(Document(BSON("txnNumber" << 2LL))));

    auto expCtx = getExpCtx();
    DocumentSourceChangeStreamSpec spec;
    spec.setResumeAfter(ResumeToken::parse(resumeToken));
    spec.setBackfillingStartAtOperationTime(floor);
    expCtx->setChangeStreamSpec(spec);

    std::deque<GetNextResult> inputs;
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEventWithResumeToken(lsid.toBSON(), "shardA", resumeToken, floor)));
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEventWithResumeToken(lsid.toBSON(), "shardB", laterToken, floor)));
    inputs.push_back(GetNextResult::makeEOF());

    auto stage = makeStage(expCtx);
    auto mock = setSource(std::move(inputs), expCtx, stage);
    disablePbrtAdvancer(stage);

    auto next = stage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_EQ(next.getDocument()["operationType"].getStringData(),
              DocumentSourceChangeStream::kEndOfTransactionOpType);
    ASSERT_EQ(next.getDocument()["clusterTime"].getTimestamp(), laterTs);
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 0UL);
    ASSERT_TRUE(stage->getNext().isEOF());
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 0UL);
}

//
// User sub-pipeline identification.

TEST_F(ChangeStreamStageTest, EndOfTransactionCapturesShardUserStagesInOrder) {
    unittest::ServerParameterGuard synthesisFlagEnabler(
        "featureFlagEndOfTransactionChangeEventSynthesis", true);
    unittest::ServerParameterGuard preciseShardTargetingEnabler(
        "featureFlagChangeStreamPreciseShardTargeting", true);
    unittest::ServerParameterGuard changeStreamReaderV2Enabler("featureFlagChangeStreamReaderV2",
                                                               true);
    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;
    ScopedChangeStreamReaderBuilderMock readerBuilder(
        std::make_unique<ChangeStreamReaderBuilderMock>());

    const std::vector<BSONObj> rawPipeline = {
        BSON("$changeStream" << BSON("showExpandedEvents" << true << "version"
                                                          << "v2"
                                                          << "showEndOfTransaction"
                                                          << "whenAvailable")),
        fromjson("{$match: {operationType: 'insert'}}"),
        fromjson("{$project: {operationType: 1}}"),
        fromjson("{$addFields: {foo: 'bar'}}")};
    auto pipeline = buildTestPipelineForCollection(rawPipeline);
    auto split = splitPipelineForTest(std::move(pipeline));

    auto* ds = findEndOfTransactionDS(*split.mergePipeline);
    ASSERT_TRUE(ds);
    const auto& userPipeline = ds->getUserPipeline();
    ASSERT_TRUE(userPipeline);

    // Only the user-defined single-document transformation stages are captured, in shard order.
    std::vector<std::string_view> names;
    for (const auto& stage : userPipeline->getSources()) {
        names.push_back(stage->getSourceName());
    }
    ASSERT_EQ(names.size(), 3UL);
    ASSERT_EQ(names[0], "$match");
    ASSERT_EQ(names[1], "$project");
    ASSERT_EQ(names[2], "$addFields");
}

TEST_F(ChangeStreamStageTest, EndOfTransactionHasNoUserPipelineWithoutUserStages) {
    unittest::ServerParameterGuard synthesisFlagEnabler(
        "featureFlagEndOfTransactionChangeEventSynthesis", true);
    unittest::ServerParameterGuard preciseShardTargetingEnabler(
        "featureFlagChangeStreamPreciseShardTargeting", true);
    unittest::ServerParameterGuard changeStreamReaderV2Enabler("featureFlagChangeStreamReaderV2",
                                                               true);
    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;
    ScopedChangeStreamReaderBuilderMock readerBuilder(
        std::make_unique<ChangeStreamReaderBuilderMock>());

    const std::vector<BSONObj> rawPipeline = {
        BSON("$changeStream" << BSON("showExpandedEvents" << true << "version"
                                                          << "v2"
                                                          << "showEndOfTransaction"
                                                          << "whenAvailable"))};
    auto pipeline = buildTestPipelineForCollection(rawPipeline);
    auto split = splitPipelineForTest(std::move(pipeline));

    auto* ds = findEndOfTransactionDS(*split.mergePipeline);
    ASSERT_TRUE(ds);
    ASSERT_FALSE(ds->getUserPipeline());
}

TEST_F(ChangeStreamStageTest, EndOfTransactionCapturesOnlySingleDocumentTransformationStages) {
    unittest::ServerParameterGuard synthesisFlagEnabler(
        "featureFlagEndOfTransactionChangeEventSynthesis", true);
    unittest::ServerParameterGuard preciseShardTargetingEnabler(
        "featureFlagChangeStreamPreciseShardTargeting", true);
    unittest::ServerParameterGuard changeStreamReaderV2Enabler("featureFlagChangeStreamReaderV2",
                                                               true);
    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;
    ScopedChangeStreamReaderBuilderMock readerBuilder(
        std::make_unique<ChangeStreamReaderBuilderMock>());

    const std::vector<BSONObj> rawPipeline = {
        BSON("$changeStream" << BSON("showExpandedEvents" << true << "version"
                                                          << "v2"
                                                          << "showEndOfTransaction"
                                                          << "whenAvailable")),
        fromjson("{$redact: {$cond: [true, '$$DESCEND', '$$PRUNE']}}")};
    auto pipeline = buildTestPipelineForCollection(rawPipeline);
    auto split = splitPipelineForTest(std::move(pipeline));

    auto* ds = findEndOfTransactionDS(*split.mergePipeline);
    ASSERT_TRUE(ds);
    const auto& userPipeline = ds->getUserPipeline();
    ASSERT_TRUE(userPipeline);
    ASSERT_EQ(userPipeline->getSources().size(), 1UL);
    ASSERT_EQ(userPipeline->getSources().front()->getSourceName(), "$redact");
}

TEST_F(ChangeStreamStageTest, EndOfTransactionDoesNotCaptureSplitLargeEventStage) {
    unittest::ServerParameterGuard synthesisFlagEnabler(
        "featureFlagEndOfTransactionChangeEventSynthesis", true);
    unittest::ServerParameterGuard preciseShardTargetingEnabler(
        "featureFlagChangeStreamPreciseShardTargeting", true);
    unittest::ServerParameterGuard changeStreamReaderV2Enabler("featureFlagChangeStreamReaderV2",
                                                               true);
    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;
    ScopedChangeStreamReaderBuilderMock readerBuilder(
        std::make_unique<ChangeStreamReaderBuilderMock>());

    const std::vector<BSONObj> rawPipeline = {
        BSON("$changeStream" << BSON("showExpandedEvents" << true << "version"
                                                          << "v2"
                                                          << "showEndOfTransaction"
                                                          << "whenAvailable")),
        fromjson("{$match: {operationType: 'insert'}}"),
        fromjson("{$changeStreamSplitLargeEvent: {}}")};
    auto pipeline = buildTestPipelineForCollection(rawPipeline);
    auto split = splitPipelineForTest(std::move(pipeline));

    auto* ds = findEndOfTransactionDS(*split.mergePipeline);
    ASSERT_TRUE(ds);
    const auto& userPipeline = ds->getUserPipeline();
    ASSERT_TRUE(userPipeline);

    // '$changeStreamSplitLargeEvent' runs on the shards only and is stateful (its output can fall
    // out of step with its input), so it must never be re-applied to synthesized events on the
    // router. Only the single-document transformation stages are re-applied.
    std::vector<std::string_view> names;
    for (const auto& stage : userPipeline->getSources()) {
        names.push_back(stage->getSourceName());
    }
    ASSERT_EQ(names.size(), 1UL);
    ASSERT_EQ(names[0], "$match");
}

//
// User sub-pipeline execution.
//

TEST_F(ChangeStreamStageTest, EndOfTransactionUserPipelineFiltersSynthesizedEvent) {
    auto userPipeline =
        makeUserPipeline(getExpCtx(), {fromjson("{$match: {operationType: 'insert'}}")});
    auto stage = make_intrusive<ChangeStreamEndOfTransactionStage>(
        kStageName, getExpCtx(), std::move(userPipeline));
    stage->setMergePositionProvider_forTest([] { return Timestamp(); });

    const BSONObj lsid = testLsid().toBSON();
    std::deque<GetNextResult> inputs;
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEvent(lsid, "shardA", Timestamp(100, 1))));
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEvent(lsid, "shardB", Timestamp(100, 2))));
    inputs.push_back(GetNextResult::makeEOF());
    auto mock = setSource(std::move(inputs), getExpCtx(), stage);

    // The synthesized event has 'operationType: endOfTransaction', which the user '$match' filters
    // out, so nothing is emitted.
    ASSERT_TRUE(stage->getNext().isEOF());
}

TEST_F(ChangeStreamStageTest, EndOfTransactionUserPipelineTransformsSynthesizedEvent) {
    auto userPipeline =
        makeUserPipeline(getExpCtx(), {fromjson("{$addFields: {synthesized: true}}")});
    auto stage = make_intrusive<ChangeStreamEndOfTransactionStage>(
        kStageName, getExpCtx(), std::move(userPipeline));
    stage->setMergePositionProvider_forTest([] { return Timestamp(); });

    const BSONObj lsid = testLsid().toBSON();
    std::deque<GetNextResult> inputs;
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEvent(lsid, "shardA", Timestamp(100, 1))));
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEvent(lsid, "shardB", Timestamp(100, 2))));
    inputs.push_back(GetNextResult::makeEOF());
    auto mock = setSource(std::move(inputs), getExpCtx(), stage);
    disablePbrtAdvancer(stage);

    auto next = stage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_EQ(next.getDocument()["operationType"].getStringData(),
              DocumentSourceChangeStream::kEndOfTransactionOpType);
    ASSERT_TRUE(next.getDocument()["synthesized"].getBool());
}

TEST_F(ChangeStreamStageTest, EndOfTransactionUserPipelineFilteredEventDoesNotAdvancePbrt) {
    auto userPipeline =
        makeUserPipeline(getExpCtx(), {fromjson("{$match: {operationType: 'insert'}}")});
    auto stage = make_intrusive<ChangeStreamEndOfTransactionStage>(
        kStageName, getExpCtx(), std::move(userPipeline));
    stage->setMergePositionProvider_forTest([] { return Timestamp(); });

    std::vector<Document> advancedTokens;
    stage->setPbrtAdvancer_forTest(
        [&advancedTokens](const Document& doc) { advancedTokens.push_back(doc); });
    stage->setMergePositionProvider_forTest([] { return Timestamp(); });

    const BSONObj lsid = testLsid().toBSON();
    std::deque<GetNextResult> inputs;
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEvent(lsid, "shardA", Timestamp(100, 1))));
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEvent(lsid, "shardB", Timestamp(100, 2))));
    inputs.push_back(GetNextResult::makeEOF());
    auto mock = setSource(std::move(inputs), getExpCtx(), stage);

    ASSERT_TRUE(stage->getNext().isEOF());
    ASSERT_TRUE(advancedTokens.empty());
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 0UL);
}

TEST_F(ChangeStreamStageTest, EndOfTransactionUserPipelineSurvivingEventAdvancesPbrt) {
    auto userPipeline =
        makeUserPipeline(getExpCtx(), {fromjson("{$addFields: {synthesized: true}}")});
    auto stage = make_intrusive<ChangeStreamEndOfTransactionStage>(
        kStageName, getExpCtx(), std::move(userPipeline));
    stage->setMergePositionProvider_forTest([] { return Timestamp(); });

    std::vector<Document> advancedTokens;
    stage->setPbrtAdvancer_forTest(
        [&advancedTokens](const Document& doc) { advancedTokens.push_back(doc); });
    stage->setMergePositionProvider_forTest([] { return Timestamp(); });

    const BSONObj lsid = testLsid().toBSON();
    std::deque<GetNextResult> inputs;
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEvent(lsid, "shardA", Timestamp(100, 1))));
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEvent(lsid, "shardB", Timestamp(100, 2))));
    inputs.push_back(GetNextResult::makeEOF());
    auto mock = setSource(std::move(inputs), getExpCtx(), stage);

    auto next = stage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_TRUE(next.getDocument()["synthesized"].getBool());
    ASSERT_EQ(advancedTokens.size(), 1UL);
    ASSERT_TRUE(advancedTokens[0]["synthesized"].getBool());
}

TEST_F(ChangeStreamStageTest, EndOfTransactionUserPipelineIsReusedForMultipleTransactions) {
    auto userPipeline =
        makeUserPipeline(getExpCtx(), {fromjson("{$addFields: {synthesized: true}}")});
    auto stage = make_intrusive<ChangeStreamEndOfTransactionStage>(
        kStageName, getExpCtx(), std::move(userPipeline));
    stage->setMergePositionProvider_forTest([] { return Timestamp(); });

    const BSONObj lsid = testLsid().toBSON();
    std::deque<GetNextResult> inputs;
    // Two independent transactions, each completed by both shards.
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEvent(lsid, "shardA", Timestamp(100, 1), /*txnNumber=*/7)));
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEvent(lsid, "shardB", Timestamp(100, 2), /*txnNumber=*/7)));
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEvent(lsid, "shardA", Timestamp(200, 1), /*txnNumber=*/8)));
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEvent(lsid, "shardB", Timestamp(200, 2), /*txnNumber=*/8)));
    inputs.push_back(GetNextResult::makeEOF());
    auto mock = setSource(std::move(inputs), getExpCtx(), stage);
    disablePbrtAdvancer(stage);

    auto first = stage->getNext();
    ASSERT_TRUE(first.isAdvanced());
    ASSERT_TRUE(first.getDocument()["synthesized"].getBool());
    ASSERT_EQ(first.getDocument()["clusterTime"].getTimestamp(), Timestamp(100, 2));

    auto second = stage->getNext();
    ASSERT_TRUE(second.isAdvanced());
    ASSERT_TRUE(second.getDocument()["synthesized"].getBool());
    ASSERT_EQ(second.getDocument()["clusterTime"].getTimestamp(), Timestamp(200, 2));

    ASSERT_TRUE(stage->getNext().isEOF());
}

//
// Explain output.
//

TEST_F(ChangeStreamStageTest, EndOfTransactionExplainReportsUserPipeline) {
    unittest::ServerParameterGuard synthesisFlagEnabler(
        "featureFlagEndOfTransactionChangeEventSynthesis", true);
    unittest::ServerParameterGuard preciseShardTargetingEnabler(
        "featureFlagChangeStreamPreciseShardTargeting", true);
    unittest::ServerParameterGuard changeStreamReaderV2Enabler("featureFlagChangeStreamReaderV2",
                                                               true);
    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;
    ScopedChangeStreamReaderBuilderMock readerBuilder(
        std::make_unique<ChangeStreamReaderBuilderMock>());

    const std::vector<BSONObj> rawPipeline = {
        BSON("$changeStream" << BSON("showExpandedEvents" << true << "version"
                                                          << "v2"
                                                          << "showEndOfTransaction"
                                                          << "whenAvailable")),
        fromjson("{$match: {operationType: 'insert'}}"),
        fromjson("{$project: {operationType: 1}}")};
    auto pipeline = buildTestPipelineForCollection(rawPipeline);
    auto split = splitPipelineForTest(std::move(pipeline));

    auto* ds = findEndOfTransactionDS(*split.mergePipeline);
    ASSERT_TRUE(ds);

    query_shape::SerializationOptions opts;
    opts.verbosity = ExplainOptions::Verbosity::kQueryPlanner;
    const Value serialized = ds->serialize(opts);

    const Value pipelineField =
        serialized.getDocument()[DocumentSourceChangeStream::kStageName]["pipeline"];
    ASSERT_EQ(pipelineField.getType(), BSONType::array);
    ASSERT_EQ(pipelineField.getArray().size(), 2UL);
}

TEST_F(ChangeStreamStageTest, EndOfTransactionUserPipelineIsNeutralForQueryShape) {
    unittest::ServerParameterGuard synthesisFlagEnabler(
        "featureFlagEndOfTransactionChangeEventSynthesis", true);
    unittest::ServerParameterGuard preciseShardTargetingEnabler(
        "featureFlagChangeStreamPreciseShardTargeting", true);
    unittest::ServerParameterGuard changeStreamReaderV2Enabler("featureFlagChangeStreamReaderV2",
                                                               true);
    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;
    ScopedChangeStreamReaderBuilderMock readerBuilder(
        std::make_unique<ChangeStreamReaderBuilderMock>());

    const std::vector<BSONObj> rawPipeline = {
        BSON("$changeStream" << BSON("showExpandedEvents" << true << "version"
                                                          << "v2"
                                                          << "showEndOfTransaction"
                                                          << "whenAvailable")),
        fromjson("{$match: {operationType: 'insert'}}"),
        fromjson("{$project: {operationType: 1}}")};
    auto pipeline = buildTestPipelineForCollection(rawPipeline);
    auto split = splitPipelineForTest(std::move(pipeline));

    auto* ds = findEndOfTransactionDS(*split.mergePipeline);
    ASSERT_TRUE(ds);
    ASSERT_TRUE(ds->getUserPipeline());

    // The query shape hash is computed from a shapifying serialization, which omits internal change
    // stream stages entirely. The user sub-pipeline reported in the explain output therefore cannot
    // affect the query shape hash.
    ASSERT_TRUE(
        ds->serialize(query_shape::SerializationOptions::kRepresentativeQueryShapeSerializeOptions)
            .missing());
}

//
// Pipeline placement.
//

TEST_F(ChangeStreamStageTest, EndOfTransactionFollowsTopologyStageInV2CollectionPipeline) {
    unittest::ServerParameterGuard synthesisFlagEnabler(
        "featureFlagEndOfTransactionChangeEventSynthesis", true);
    unittest::ServerParameterGuard preciseShardTargetingEnabler(
        "featureFlagChangeStreamPreciseShardTargeting", true);
    unittest::ServerParameterGuard changeStreamReaderV2Enabler("featureFlagChangeStreamReaderV2",
                                                               true);

    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;
    ScopedChangeStreamReaderBuilderMock readerBuilder(
        std::make_unique<ChangeStreamReaderBuilderMock>());

    const std::vector<BSONObj> rawPipeline = {
        BSON("$changeStream" << BSON("showExpandedEvents" << true << "version"
                                                          << "v2"
                                                          << "showEndOfTransaction"
                                                          << "whenAvailable"))};

    auto pipeline = buildTestPipelineForCollection(rawPipeline);

    assertStageImmediatelyFollows(
        *pipeline, change_stream_constants::stage_names::kHandleTopologyChangeV2, kStageName);
}

TEST_F(ChangeStreamStageTest, EndOfTransactionFollowsTopologyStageInV2DatabasePipeline) {
    unittest::ServerParameterGuard synthesisFlagEnabler(
        "featureFlagEndOfTransactionChangeEventSynthesis", true);
    unittest::ServerParameterGuard preciseShardTargetingEnabler(
        "featureFlagChangeStreamPreciseShardTargeting", true);
    unittest::ServerParameterGuard changeStreamReaderV2Enabler("featureFlagChangeStreamReaderV2",
                                                               true);

    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;
    ScopedChangeStreamReaderBuilderMock readerBuilder(
        std::make_unique<ChangeStreamReaderBuilderMock>());

    const std::vector<BSONObj> rawPipeline = {
        BSON("$changeStream" << BSON("showExpandedEvents" << true << "version"
                                                          << "v2"
                                                          << "showEndOfTransaction"
                                                          << "required"))};

    auto pipeline = buildTestPipelineForDatabase(rawPipeline);

    assertStageImmediatelyFollows(
        *pipeline, change_stream_constants::stage_names::kHandleTopologyChangeV2, kStageName);
}

TEST_F(ChangeStreamStageTest, EndOfTransactionAbsentWithoutOptInInV2RouterPipeline) {
    unittest::ServerParameterGuard preciseShardTargetingEnabler(
        "featureFlagChangeStreamPreciseShardTargeting", true);
    unittest::ServerParameterGuard changeStreamReaderV2Enabler("featureFlagChangeStreamReaderV2",
                                                               true);

    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;
    ScopedChangeStreamReaderBuilderMock readerBuilder(
        std::make_unique<ChangeStreamReaderBuilderMock>());

    const std::vector<BSONObj> rawPipeline = {
        BSON("$changeStream" << BSON("showExpandedEvents" << true << "version" << "v2"))};

    auto pipeline = buildTestPipelineForCollection(rawPipeline);

    ASSERT_TRUE(pipelineContainsStage(
        *pipeline, change_stream_constants::stage_names::kHandleTopologyChangeV2));
    ASSERT_FALSE(pipelineContainsStage(*pipeline, kStageName));
}

TEST_F(ChangeStreamStageTest, EndOfTransactionAbsentWhenOptionIsOffInV2RouterPipeline) {
    unittest::ServerParameterGuard preciseShardTargetingEnabler(
        "featureFlagChangeStreamPreciseShardTargeting", true);
    unittest::ServerParameterGuard changeStreamReaderV2Enabler("featureFlagChangeStreamReaderV2",
                                                               true);

    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock;
    ScopedChangeStreamReaderBuilderMock readerBuilder(
        std::make_unique<ChangeStreamReaderBuilderMock>());

    const std::vector<BSONObj> rawPipeline = {
        BSON("$changeStream" << BSON("showExpandedEvents" << true << "version"
                                                          << "v2"
                                                          << "showEndOfTransaction"
                                                          << "off"))};

    auto pipeline = buildTestPipelineForCollection(rawPipeline);

    ASSERT_TRUE(pipelineContainsStage(
        *pipeline, change_stream_constants::stage_names::kHandleTopologyChangeV2));
    ASSERT_FALSE(pipelineContainsStage(*pipeline, kStageName));
}

TEST_F(ChangeStreamStageTest, EndOfTransactionAbsentInV1RouterPipeline) {
    const std::vector<BSONObj> rawPipeline = {kShowExpandedEventsSpec};

    auto pipeline = buildTestPipelineForCollection(rawPipeline);

    ASSERT_TRUE(pipelineContainsStage(*pipeline,
                                      change_stream_constants::stage_names::kHandleTopologyChange));
    ASSERT_FALSE(pipelineContainsStage(*pipeline, kStageName));
}

TEST_F(ChangeStreamStageTest, EndOfTransactionAbsentWhenNotOnRouter) {
    const std::vector<BSONObj> rawPipeline = {kShowExpandedEventsSpec};

    auto expCtx = getExpCtx();
    expCtx->setNamespaceString(
        NamespaceString::createNamespaceString_forTest(boost::none, "a.collection"));
    expCtx->setInRouter(false);

    auto pipeline =
        pipeline_factory::makePipeline(rawPipeline, expCtx, pipeline_factory::kOptionsMinimal);
    pipeline_optimization::optimizePipeline(*pipeline);

    ASSERT_FALSE(pipelineContainsStage(
        *pipeline, change_stream_constants::stage_names::kHandleTopologyChangeV2));
    ASSERT_FALSE(pipelineContainsStage(*pipeline, kStageName));
}

//
// End-to-end synthesis through the router merge pipeline.
//

const BSONObj kEndOfTransactionSpec =
    BSON("$changeStream" << BSON("version" << "v2" << "showEndOfTransaction" << "whenAvailable"));
const BSONObj kEndOfTransactionExpandedSpec = BSON(
    "$changeStream" << BSON("showExpandedEvents" << true << "version" << "v2"
                                                 << "showEndOfTransaction" << "whenAvailable"));
const BSONObj kEndOfTransactionClusterSpec = BSON(
    "$changeStream" << BSON("allChangesForCluster" << true << "showExpandedEvents" << true
                                                   << "version" << "v2" << "showEndOfTransaction"
                                                   << "whenAvailable"));

TEST_F(ChangeStreamStageTest, EndOfTransactionStreamSynthesizesForCollectionScope) {
    const auto lsid = testLsid();
    auto results = runEndOfTransactionStream(
        getExpCtx(),
        ChangeStreamType::kCollection,
        {kEndOfTransactionExpandedSpec},
        makeTransactionInputs(ChangeStreamType::kCollection, lsid, /*txnNumber=*/7));

    ASSERT_EQ(results.size(), 4UL);
    ASSERT_EQ(results[0]["operationType"].getStringData(), "insert");
    ASSERT_EQ(results[1]["operationType"].getStringData(), "update");
    ASSERT_EQ(results[2]["operationType"].getStringData(), "delete");
    ASSERT_EQ(results[3]["operationType"].getStringData(),
              DocumentSourceChangeStream::kEndOfTransactionOpType);
    ASSERT_EQ(results[3]["clusterTime"].getTimestamp(), Timestamp(100, 5));
    ASSERT_EQ(results[3]["txnNumber"].getLong(), 7LL);
    ASSERT_BSONOBJ_EQ(results[3]["_id"].getDocument().toBson(),
                      makeResumeTokenForControlEvent(Timestamp(100, 5)).toBson());
    ASSERT_BSONOBJ_EQ(results[3]["operationDescription"].getDocument().toBson(),
                      BSON("lsid" << lsid.toBSON() << "txnNumber" << 7LL));
    ASSERT(results[3]["endOfTransactionScopes"].missing());
}

TEST_F(ChangeStreamStageTest, EndOfTransactionStreamSynthesizesForDatabaseScope) {
    const auto lsid = testLsid();
    auto results = runEndOfTransactionStream(
        getExpCtx(),
        ChangeStreamType::kDatabase,
        {kEndOfTransactionExpandedSpec},
        makeTransactionInputs(ChangeStreamType::kDatabase, lsid, /*txnNumber=*/7));

    ASSERT_EQ(results.size(), 4UL);
    ASSERT_EQ(results[3]["operationType"].getStringData(),
              DocumentSourceChangeStream::kEndOfTransactionOpType);
    ASSERT_EQ(results[3]["clusterTime"].getTimestamp(), Timestamp(100, 5));
}

TEST_F(ChangeStreamStageTest, EndOfTransactionStreamSynthesizesForClusterScope) {
    const auto lsid = testLsid();
    auto results = runEndOfTransactionStream(
        getExpCtx(),
        ChangeStreamType::kAllDatabases,
        {kEndOfTransactionClusterSpec},
        makeTransactionInputs(ChangeStreamType::kAllDatabases, lsid, /*txnNumber=*/7));

    ASSERT_EQ(results.size(), 4UL);
    ASSERT_EQ(results[3]["operationType"].getStringData(),
              DocumentSourceChangeStream::kEndOfTransactionOpType);
    ASSERT_EQ(results[3]["clusterTime"].getTimestamp(), Timestamp(100, 5));
}

TEST_F(ChangeStreamStageTest, EndOfTransactionStreamSynthesizesWithoutShowExpandedEvents) {
    const auto lsid = testLsid();
    auto results = runEndOfTransactionStream(
        getExpCtx(),
        ChangeStreamType::kCollection,
        {kEndOfTransactionSpec},
        makeTransactionInputs(ChangeStreamType::kCollection, lsid, /*txnNumber=*/7));

    // The classic operation-type filter is present when 'showExpandedEvents' is off; it admits
    // 'endOfTransaction' because the stream opted in.
    ASSERT_EQ(results.size(), 4UL);
    ASSERT_EQ(results[3]["operationType"].getStringData(),
              DocumentSourceChangeStream::kEndOfTransactionOpType);
}

TEST_F(ChangeStreamStageTest, EndOfTransactionStreamUserMatchFiltersSynthesizedEvent) {
    const auto lsid = testLsid();
    std::deque<GetNextResult> inputs;
    inputs.push_back(makeChangeEvent("insert", lsid, /*txnNumber=*/7, Timestamp(100, 1)));
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(makeEndOfTransactionControlEvent(
        ChangeStreamType::kCollection, "shardA", lsid, /*txnNumber=*/7, Timestamp(100, 4))));
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(makeEndOfTransactionControlEvent(
        ChangeStreamType::kCollection, "shardB", lsid, /*txnNumber=*/7, Timestamp(100, 5))));

    auto results = runEndOfTransactionStream(
        getExpCtx(),
        ChangeStreamType::kCollection,
        {kEndOfTransactionExpandedSpec, fromjson("{$match: {operationType: 'insert'}}")},
        std::move(inputs));

    // The user '$match' runs on the shards, so only the insert reaches the router; the synthesized
    // 'endOfTransaction' event is filtered out by the re-applied user pipeline.
    ASSERT_EQ(results.size(), 1UL);
    ASSERT_EQ(results[0]["operationType"].getStringData(), "insert");
}

TEST_F(ChangeStreamStageTest, EndOfTransactionStreamUserProjectTransformsSynthesizedEvent) {
    const auto lsid = testLsid();
    auto results = runEndOfTransactionStream(
        getExpCtx(),
        ChangeStreamType::kCollection,
        {kEndOfTransactionExpandedSpec, fromjson("{$project: {operationType: 1, txnNumber: 1}}")},
        makeTransactionInputs(ChangeStreamType::kCollection, lsid, /*txnNumber=*/7));

    // The synthesized 'endOfTransaction' event is projected down to the requested fields.
    ASSERT_EQ(results.size(), 4UL);
    ASSERT_EQ(results[3]["operationType"].getStringData(),
              DocumentSourceChangeStream::kEndOfTransactionOpType);
    ASSERT_EQ(results[3]["txnNumber"].getLong(), 7LL);
    ASSERT(results[3]["clusterTime"].missing());
}

TEST_F(ChangeStreamStageTest, EndOfTransactionStreamDoesNotReapplySplitLargeEvent) {
    const auto lsid = testLsid();
    auto results = runEndOfTransactionStream(
        getExpCtx(),
        ChangeStreamType::kCollection,
        {kEndOfTransactionExpandedSpec, fromjson("{$changeStreamSplitLargeEvent: {}}")},
        makeTransactionInputs(ChangeStreamType::kCollection, lsid, /*txnNumber=*/7));

    // '$changeStreamSplitLargeEvent' runs on the shards only, so the router emits the synthesized
    // event without splitting it.
    ASSERT_EQ(results.size(), 4UL);
    ASSERT_EQ(results[3]["operationType"].getStringData(),
              DocumentSourceChangeStream::kEndOfTransactionOpType);
}

TEST_F(ChangeStreamStageTest, EndOfTransactionStreamSynthesizesForMultipleTransactions) {
    const auto lsid = testLsid();
    std::deque<GetNextResult> inputs;
    for (auto txnNumber : {7LL, 8LL}) {
        auto txn = makeTransactionInputs(ChangeStreamType::kCollection, lsid, txnNumber);
        inputs.insert(
            inputs.end(), std::make_move_iterator(txn.begin()), std::make_move_iterator(txn.end()));
    }

    auto results = runEndOfTransactionStream(getExpCtx(),
                                             ChangeStreamType::kCollection,
                                             {kEndOfTransactionExpandedSpec},
                                             std::move(inputs));

    ASSERT_EQ(results.size(), 8UL);
    ASSERT_EQ(results[3]["operationType"].getStringData(),
              DocumentSourceChangeStream::kEndOfTransactionOpType);
    ASSERT_EQ(results[3]["txnNumber"].getLong(), 7LL);
    ASSERT_EQ(results[7]["operationType"].getStringData(),
              DocumentSourceChangeStream::kEndOfTransactionOpType);
    ASSERT_EQ(results[7]["txnNumber"].getLong(), 8LL);
}

// Synthesis metrics.
//

// The EOT metrics are process-global and eagerly registered; the capturer is created first so the
// recorded deltas are collected on demand. Reads are deltas against a "before" reading because
// other tests in the binary may have bumped the same counters.
class EndOfTransactionStageMetricsTest : public ChangeStreamStageTest {};

TEST_F(EndOfTransactionStageMetricsTest, TrackedTransactionsFollowAggregatorEntries) {
    otel::metrics::OtelMetricsCapturer capturer;
    if (!capturer.canReadMetrics()) {
        return;
    }
    auto stage = makeStage(getExpCtx());
    disablePbrtAdvancer(stage);

    const BSONObj lsid = testLsid().toBSON();
    std::deque<GetNextResult> inputs;
    // The first participant record creates the tracked entry; the transaction is not yet complete
    // for the watched scope, so nothing is emitted.
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEvent(lsid, "shardA", Timestamp(100, 1))));

    auto trackedBefore = capturer.readInt64Counter(
        otel::metrics::MetricNames::kChangeStreamEndOfTransactionSynthesisTransactionsTracked);
    {
        auto mock = setSource(std::move(inputs), getExpCtx(), stage);
        ASSERT(stage->getNext().isEOF());
        ASSERT_EQ(stage->numTrackedTransactions_forTest(), 1UL);
    }
    ASSERT_EQ(
        capturer.readInt64Counter(
            otel::metrics::MetricNames::kChangeStreamEndOfTransactionSynthesisTransactionsTracked),
        trackedBefore + 1);

    // The completing record from the second participant erases the entry.
    std::deque<GetNextResult> completing;
    completing.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEvent(lsid, "shardB", Timestamp(100, 2))));
    completing.push_back(GetNextResult::makeEOF());
    {
        auto mock = setSource(std::move(completing), getExpCtx(), stage);
        ASSERT(!stage->getNext().isEOF());
    }
    ASSERT_EQ(
        capturer.readInt64Counter(
            otel::metrics::MetricNames::kChangeStreamEndOfTransactionSynthesisTransactionsTracked),
        trackedBefore);
}

// Reads the int64 gauge at 'path' from the rendered RouterServer metric tree. The OTEL capturer
// cannot read metrics on every platform (canReadMetrics() is false on macOS), but tree rendering
// works locally. The gauges are process-global, so callers must compare relative deltas.
long long readGaugeFromMetricTree(std::string_view path) {
    BSONObjBuilder bob;
    globalMetricTreeSet()[ClusterRole::RouterServer].appendTo(bob);
    // 'obj()' is destructive and hands the buffer to the returned BSONObj, so it must outlive the
    // BSONElement that points into it.
    BSONObj root = bob.obj();
    auto element = bson::extractElementAtDottedPath(root, path);
    ASSERT(!element.eoo());
    return element.numberLong();
}

long long readTrackedGaugeFromMetricTree() {
    return readGaugeFromMetricTree(
        "metrics.changeStreams.endOfTransaction.synthesis.transactions.tracked");
}

long long readTrackedBytesFromMetricTree() {
    return readGaugeFromMetricTree(
        "metrics.changeStreams.endOfTransaction.synthesis.transactions.trackedBytes");
}

// The tracked-bytes gauge rises when an entry is buffered, tracks the entry's growth, and returns
// to its baseline once the entry is removed.
TEST_F(EndOfTransactionStageMetricsTest, TrackedBytesFollowAggregatorEntries) {
    auto stage = makeStage(getExpCtx());
    disablePbrtAdvancer(stage);

    const BSONObj lsid = testLsid().toBSON();
    const auto bytesBefore = readTrackedBytesFromMetricTree();

    // One of three participants: the entry is created but the transaction is not complete.
    std::deque<GetNextResult> first;
    first.push_back(GetNextResult::makeAdvancedControlDocument(makeAccountingControlEventForShards(
        lsid, "shardA", Timestamp(100, 1), {"shardA", "shardB", "shardC"})));
    {
        auto mock = setSource(std::move(first), getExpCtx(), stage);
        ASSERT(stage->getNext().isEOF());
        ASSERT_EQ(stage->numTrackedTransactions_forTest(), 1UL);
    }
    const auto bytesAfterInsert = readTrackedBytesFromMetricTree();
    ASSERT_GT(bytesAfterInsert, bytesBefore);

    // A second participant grows the tracked entry's 'seen' set without completing it; the gauge
    // must track the growth.
    std::deque<GetNextResult> second;
    second.push_back(GetNextResult::makeAdvancedControlDocument(makeAccountingControlEventForShards(
        lsid, "shardB", Timestamp(100, 2), {"shardA", "shardB", "shardC"})));
    {
        auto mock = setSource(std::move(second), getExpCtx(), stage);
        ASSERT(stage->getNext().isEOF());
        ASSERT_EQ(stage->numTrackedTransactions_forTest(), 1UL);
    }
    const auto bytesAfterGrowth = readTrackedBytesFromMetricTree();
    ASSERT_GT(bytesAfterGrowth, bytesAfterInsert);

    // The third participant completes the transaction and erases the entry; the gauge drains back.
    std::deque<GetNextResult> completing;
    completing.push_back(
        GetNextResult::makeAdvancedControlDocument(makeAccountingControlEventForShards(
            lsid, "shardC", Timestamp(100, 3), {"shardA", "shardB", "shardC"})));
    completing.push_back(GetNextResult::makeEOF());
    {
        auto mock = setSource(std::move(completing), getExpCtx(), stage);
        ASSERT(!stage->getNext().isEOF());
    }
    ASSERT_EQ(readTrackedBytesFromMetricTree(), bytesBefore);
}

// Entries still pending when the aggregator is destroyed must drain the tracked-bytes gauge,
// exactly as set-based completion does.
TEST_F(EndOfTransactionStageMetricsTest, TrackedBytesDrainOnStageDestruction) {
    auto stage = makeStage(getExpCtx());
    disablePbrtAdvancer(stage);

    const BSONObj lsid = testLsid().toBSON();
    std::deque<GetNextResult> inputs;
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEvent(lsid, "shardA", Timestamp(100, 1))));

    const auto bytesBefore = readTrackedBytesFromMetricTree();
    {
        auto mock = setSource(std::move(inputs), getExpCtx(), stage);
        ASSERT(stage->getNext().isEOF());
        ASSERT_EQ(stage->numTrackedTransactions_forTest(), 1UL);
        ASSERT_GT(readTrackedBytesFromMetricTree(), bytesBefore);
        // Destroy the stage (and with it the aggregator holding the pending entry) while the mock
        // source is still alive. The gauge must return to its before-value without a completion.
        stage.reset();
    }
    ASSERT_EQ(readTrackedBytesFromMetricTree(), bytesBefore);
}

// Entries still pending when the aggregator is destroyed (cursor kill, pipeline teardown) are
// removed without a completion, so destruction must drain the process-global tracked gauge back
// down, exactly as set-based completion does.
TEST_F(EndOfTransactionStageMetricsTest, TrackedTransactionsDrainOnStageDestruction) {
    auto stage = makeStage(getExpCtx());
    disablePbrtAdvancer(stage);

    const BSONObj lsid = testLsid().toBSON();
    std::deque<GetNextResult> inputs;
    // The first participant record creates the tracked entry; the transaction is not yet complete
    // for the watched scope, so nothing is emitted.
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEvent(lsid, "shardA", Timestamp(100, 1))));

    const auto trackedBefore = readTrackedGaugeFromMetricTree();
    {
        auto mock = setSource(std::move(inputs), getExpCtx(), stage);
        ASSERT(stage->getNext().isEOF());
        ASSERT_EQ(stage->numTrackedTransactions_forTest(), 1UL);
        ASSERT_EQ(readTrackedGaugeFromMetricTree(), trackedBefore + 1);
        // Destroy the stage (and with it the aggregator holding the pending entry) while the
        // mock source is still alive. The gauge must return to its before-value without a
        // completion.
        stage.reset();
    }
    ASSERT_EQ(readTrackedGaugeFromMetricTree(), trackedBefore);
}

// 'dropTransaction' must undo the tracking increment; otherwise the gauge stays inflated until the
// process restarts, since the destructor only drains entries still in the map.
TEST_F(EndOfTransactionStageMetricsTest, DroppedTransactionLowersTheTrackedGauge) {
    auto expCtx = getExpCtx();
    DocumentSourceChangeStreamSpec spec;
    spec.setStartAtOperationTime(Timestamp(100, 10));
    spec.setShowEndOfTransaction(ShowEndOfTransactionModeEnum::kWhenAvailable);
    expCtx->setChangeStreamSpec(spec);

    QueryKnobGuardForTest lookbackGuard(expCtx->getOperationContext(),
                                        "internalChangeStreamEndOfTransactionMaxLookbackSeconds",
                                        30);

    auto stage = makeStage(expCtx);
    disablePbrtAdvancer(stage);

    const BSONObj lsid = testLsid().toBSON();
    std::deque<GetNextResult> inputs;
    // The first participant record's floor is its cluster time, at or after the resume point, so
    // the transaction is tracked but not yet complete for the watched scope.
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEvent(lsid, "shardA", Timestamp(100, 20))));
    // The second participant record's commit floor lies 90 seconds behind the resume point, beyond
    // the 30-second maximum, so its lookback is refused and the transaction is abandoned.
    inputs.push_back(
        GetNextResult::makeAdvancedControlDocument(makeAccountingControlEventWithCommitTimestamp(
            lsid, "shardB", Timestamp(100, 30), Timestamp(10, 1))));
    inputs.push_back(GetNextResult::makeEOF());

    const auto trackedBefore = readTrackedGaugeFromMetricTree();
    auto mock = setSource(std::move(inputs), expCtx, stage);
    ASSERT(stage->getNext().isEOF());
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 0UL);
    // The abandoned transaction's entry was dropped, so the gauge returns to its before-value.
    ASSERT_EQ(readTrackedGaugeFromMetricTree(), trackedBefore);
}

// A lookback refused because its floor is beyond the maximum distance is counted by the
// lookback-distance-exceeded metric.
TEST_F(EndOfTransactionStageMetricsTest, LookbackDistanceExceededCountsRefusals) {
    otel::metrics::OtelMetricsCapturer capturer;
    if (!capturer.canReadMetrics()) {
        return;
    }
    auto expCtx = getExpCtx();
    DocumentSourceChangeStreamSpec spec;
    spec.setStartAtOperationTime(Timestamp(100, 10));
    spec.setShowEndOfTransaction(ShowEndOfTransactionModeEnum::kWhenAvailable);
    expCtx->setChangeStreamSpec(spec);

    QueryKnobGuardForTest lookbackGuard(expCtx->getOperationContext(),
                                        "internalChangeStreamEndOfTransactionMaxLookbackSeconds",
                                        30);

    auto stage = makeStage(expCtx);
    disablePbrtAdvancer(stage);

    const BSONObj lsid = testLsid().toBSON();
    const auto refusedBefore = capturer.readInt64Counter(
        otel::metrics::MetricNames::kChangeStreamEndOfTransactionLookbackDistanceExceeded);

    std::deque<GetNextResult> inputs;
    // A live record whose commit floor lies 90 seconds behind the resume point, beyond the
    // 30-second maximum, is refused.
    inputs.push_back(
        GetNextResult::makeAdvancedControlDocument(makeAccountingControlEventWithCommitTimestamp(
            lsid, "shardA", Timestamp(100, 20), Timestamp(10, 1))));
    inputs.push_back(GetNextResult::makeEOF());
    auto mock = setSource(std::move(inputs), expCtx, stage);

    ASSERT(stage->getNext().isEOF());
    ASSERT_EQ(
        capturer.readInt64Counter(
            otel::metrics::MetricNames::kChangeStreamEndOfTransactionLookbackDistanceExceeded),
        refusedBefore + 1);
}

// The event counter counts only events that survive the user pipeline: a filtered event is not
// emitted to the consumer and must not be counted; a surviving event is counted exactly once.
TEST_F(EndOfTransactionStageMetricsTest, EventCountedOnlyWhenSurvivingUserPipeline) {
    otel::metrics::OtelMetricsCapturer capturer;
    if (!capturer.canReadMetrics()) {
        return;
    }
    const BSONObj lsid = testLsid().toBSON();
    auto makeInputs = [&] {
        std::deque<GetNextResult> inputs;
        inputs.push_back(GetNextResult::makeAdvancedControlDocument(
            makeAccountingControlEvent(lsid, "shardA", Timestamp(100, 1))));
        inputs.push_back(GetNextResult::makeAdvancedControlDocument(
            makeAccountingControlEvent(lsid, "shardB", Timestamp(100, 2))));
        inputs.push_back(GetNextResult::makeEOF());
        return inputs;
    };

    // A user pipeline that filters the endOfTransaction event out: nothing is emitted, so the
    // counter must not move.
    {
        auto userPipeline =
            makeUserPipeline(getExpCtx(), {fromjson("{$match: {operationType: 'insert'}}")});
        auto stage = make_intrusive<ChangeStreamEndOfTransactionStage>(
            kStageName, getExpCtx(), std::move(userPipeline));
        disablePbrtAdvancer(stage);

        const auto eventsBefore = capturer.readInt64Counter(
            otel::metrics::MetricNames::kChangeStreamEventEndOfTransactionEmitted);
        auto mock = setSource(makeInputs(), getExpCtx(), stage);
        ASSERT(stage->getNext().isEOF());
        ASSERT_EQ(capturer.readInt64Counter(
                      otel::metrics::MetricNames::kChangeStreamEventEndOfTransactionEmitted),
                  eventsBefore);
    }

    // No user pipeline: the event survives and is counted.
    {
        auto stage = makeStage(getExpCtx());
        disablePbrtAdvancer(stage);

        const auto eventsBefore = capturer.readInt64Counter(
            otel::metrics::MetricNames::kChangeStreamEventEndOfTransactionEmitted);
        auto mock = setSource(makeInputs(), getExpCtx(), stage);
        auto result = stage->getNext();
        ASSERT(result.isAdvanced());
        ASSERT_EQ(result.getDocument()["operationType"].getStringData(),
                  DocumentSourceChangeStream::kEndOfTransactionOpType);
        ASSERT_EQ(capturer.readInt64Counter(
                      otel::metrics::MetricNames::kChangeStreamEventEndOfTransactionEmitted),
                  eventsBefore + 1);
    }
}

// Without a user pipeline, the surviving event is forwarded to the advancer exactly as emitted:
// this is the delivery gate for the production forwarder, which advances the merger's
// client-visible post-batch resume token and bumps the synthesis pbrtBumps counter.
TEST_F(ChangeStreamStageTest, EndOfTransactionSurvivingEventIsForwardedToThePbrtAdvancer) {
    auto stage = makeStage(getExpCtx());  // No user pipeline: nothing filters the event.

    std::vector<Document> forwardedEvents;
    stage->setPbrtAdvancer_forTest(
        [&forwardedEvents](const Document& doc) { forwardedEvents.push_back(doc); });
    stage->setMergePositionProvider_forTest([] { return Timestamp(); });

    const BSONObj lsid = testLsid().toBSON();
    std::deque<GetNextResult> inputs;
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEvent(lsid, "shardA", Timestamp(100, 1))));
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEvent(lsid, "shardB", Timestamp(100, 2))));
    inputs.push_back(GetNextResult::makeEOF());

    auto mock = setSource(std::move(inputs), getExpCtx(), stage);
    auto result = stage->getNext();
    ASSERT(result.isAdvanced());
    ASSERT_EQ(result.getDocument()["operationType"].getStringData(),
              DocumentSourceChangeStream::kEndOfTransactionOpType);

    ASSERT_EQ(forwardedEvents.size(), 1UL);
    ASSERT_DOCUMENT_EQ(forwardedEvents[0], result.getDocument());
}

//
// Eviction of overdue entries.
//
// The sweep compares each entry's largest timestamp against the results merger's merge position,
// read through a provider that tests replace. The delay knob defaults to 600 seconds.
//
class EndOfTransactionStageEvictionTest : public ChangeStreamStageTest {
protected:
    void setUp() override {
        ChangeStreamStageTest::setUp();
        // The eviction-log suppressors are process-wide: without a reset, an eviction in a previous
        // test could suppress this test's log to Debug(2), which is filtered out before capture.
        _mockClock.reset();
        resetEvictionLogSeveritySuppressors_forTest(&_mockClock);
    }

    void tearDown() override {
        resetEvictionLogSeveritySuppressors_forTest(nullptr);
        ChangeStreamStageTest::tearDown();
    }

    boost::intrusive_ptr<ChangeStreamEndOfTransactionStage> makeEvictionStage(
        ShowEndOfTransactionModeEnum mode, Timestamp* mergePosition) {
        setShowEndOfTransaction(getExpCtx(), mode);
        auto stage = makeStage(getExpCtx());
        disablePbrtAdvancer(stage);
        stage->setMergePositionProvider_forTest([mergePosition] { return *mergePosition; });
        return stage;
    }

    // One participant's record for a transaction that needs both shardA and shardB.
    static GetNextResult partialRecord(long long txnNumber, Timestamp ts) {
        return GetNextResult::makeAdvancedControlDocument(
            makeAccountingControlEvent(testLsid().toBSON(), "shardA", ts, txnNumber));
    }

    ClockSourceMock _mockClock;
};

TEST_F(EndOfTransactionStageEvictionTest, WhenAvailableDropsOverdueEntryAndStreamContinues) {
    Timestamp mergePosition(100, 0);
    auto stage = makeEvictionStage(ShowEndOfTransactionModeEnum::kWhenAvailable, &mergePosition);

    std::deque<GetNextResult> inputs;
    inputs.push_back(partialRecord(7, Timestamp(100, 1)));
    inputs.push_back(GetNextResult(Document(BSON("operationType" << "insert"))));
    inputs.push_back(GetNextResult::makeEOF());
    auto mock = setSource(std::move(inputs), getExpCtx(), stage);

    // The record is swallowed and tracked; the merge position has not moved, so nothing is evicted.
    auto next = stage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 1UL);

    // Advance the merge position by more than the delay (600s): the entry is dropped silently.
    mergePosition = Timestamp(701, 0);
    ASSERT_TRUE(stage->getNext().isEOF());
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 0UL);
}

// Evicting an overdue entry must release the bytes it reported, exactly as completion does.
TEST_F(EndOfTransactionStageEvictionTest, EvictionDrainsTheTrackedBytesGauge) {
    Timestamp mergePosition(100, 0);
    auto stage = makeEvictionStage(ShowEndOfTransactionModeEnum::kWhenAvailable, &mergePosition);

    std::deque<GetNextResult> inputs;
    inputs.push_back(partialRecord(7, Timestamp(100, 1)));
    inputs.push_back(GetNextResult::makeEOF());
    auto mock = setSource(std::move(inputs), getExpCtx(), stage);

    const auto bytesBefore = readTrackedBytesFromMetricTree();
    ASSERT_TRUE(stage->getNext().isEOF());
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 1UL);
    ASSERT_GT(readTrackedBytesFromMetricTree(), bytesBefore);

    // Advance the merge position past the delay: the sweep evicts the entry and must release its
    // bytes.
    mergePosition = Timestamp(701, 0);
    ASSERT_TRUE(stage->getNext().isEOF());
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 0UL);
    ASSERT_EQ(readTrackedBytesFromMetricTree(), bytesBefore);
}

TEST_F(EndOfTransactionStageEvictionTest, EntryJustInsideTheDelayIsKept) {
    Timestamp mergePosition(700, 99);
    auto stage = makeEvictionStage(ShowEndOfTransactionModeEnum::kWhenAvailable, &mergePosition);

    std::deque<GetNextResult> inputs;
    inputs.push_back(partialRecord(7, Timestamp(100, 1)));
    inputs.push_back(GetNextResult::makeEOF());
    auto mock = setSource(std::move(inputs), getExpCtx(), stage);

    ASSERT_TRUE(stage->getNext().isEOF());
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 1UL);
}

TEST_F(EndOfTransactionStageEvictionTest, RequiredFailsTheStreamOnOverdueEntry) {
    Timestamp mergePosition(701, 0);
    auto stage = makeEvictionStage(ShowEndOfTransactionModeEnum::kRequired, &mergePosition);

    std::deque<GetNextResult> inputs;
    inputs.push_back(partialRecord(7, Timestamp(100, 1)));
    inputs.push_back(GetNextResult::makeEOF());
    auto mock = setSource(std::move(inputs), getExpCtx(), stage);

    // The error names the shard whose record never arrived.
    ASSERT_THROWS_WITH_CHECK(stage->getNext(), DBException, [](const DBException& ex) {
        ASSERT_EQ(ex.code(), ErrorCodes::ChangeStreamEndOfTransactionEvicted);
        ASSERT_STRING_CONTAINS(ex.reason(), "missing shards: shardB");
    });
    // The entry was removed before the failure, so the stage state stays consistent.
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 0UL);
}

TEST_F(EndOfTransactionStageEvictionTest, CompletedTransactionIsEmittedAndNotEvicted) {
    Timestamp mergePosition(100, 0);
    auto stage = makeEvictionStage(ShowEndOfTransactionModeEnum::kRequired, &mergePosition);

    std::deque<GetNextResult> inputs;
    inputs.push_back(partialRecord(7, Timestamp(100, 1)));
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEvent(testLsid().toBSON(), "shardB", Timestamp(100, 2))));
    inputs.push_back(GetNextResult::makeEOF());
    auto mock = setSource(std::move(inputs), getExpCtx(), stage);

    auto next = stage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_EQ(next.getDocument()["operationType"].getStringData(),
              DocumentSourceChangeStream::kEndOfTransactionOpType);
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 0UL);

    // Nothing is tracked any more, so a later jump of the merge position evicts nothing and a
    // required stream does not fail.
    mergePosition = Timestamp(100000, 0);
    ASSERT_TRUE(stage->getNext().isEOF());
}

TEST_F(EndOfTransactionStageEvictionTest, NoMergePositionReadWhenNothingIsTracked) {
    int reads = 0;
    setShowEndOfTransaction(getExpCtx(), ShowEndOfTransactionModeEnum::kRequired);
    auto stage = makeStage(getExpCtx());
    disablePbrtAdvancer(stage);
    stage->setMergePositionProvider_forTest([&reads] {
        ++reads;
        return Timestamp(1000000, 0);
    });

    std::deque<GetNextResult> inputs;
    inputs.push_back(GetNextResult(Document(BSON("operationType" << "insert"))));
    inputs.push_back(GetNextResult::makeEOF());
    auto mock = setSource(std::move(inputs), getExpCtx(), stage);

    ASSERT_TRUE(stage->getNext().isAdvanced());
    ASSERT_TRUE(stage->getNext().isEOF());
    ASSERT_EQ(reads, 0);
}

TEST_F(EndOfTransactionStageEvictionTest, WhenAvailableEvictionBumpsEvictedCounter) {
    otel::metrics::OtelMetricsCapturer capturer;
    if (!capturer.canReadMetrics()) {
        return;
    }
    Timestamp mergePosition(100, 0);
    auto stage = makeEvictionStage(ShowEndOfTransactionModeEnum::kWhenAvailable, &mergePosition);

    std::deque<GetNextResult> inputs;
    inputs.push_back(partialRecord(7, Timestamp(100, 1)));
    inputs.push_back(GetNextResult::makeEOF());
    auto mock = setSource(std::move(inputs), getExpCtx(), stage);

    const auto before = capturer.readInt64Counter(
        otel::metrics::MetricNames::
            kChangeStreamEndOfTransactionSynthesisTransactionsEvictedEntries);
    mergePosition = Timestamp(701, 0);
    ASSERT_TRUE(stage->getNext().isEOF());
    ASSERT_EQ(capturer.readInt64Counter(
                  otel::metrics::MetricNames::
                      kChangeStreamEndOfTransactionSynthesisTransactionsEvictedEntries),
              before + 1);
}


TEST_F(EndOfTransactionStageEvictionTest, RequiredEvictionBumpsEvictedCounterAndFailsTheStream) {
    otel::metrics::OtelMetricsCapturer capturer;
    if (!capturer.canReadMetrics()) {
        return;
    }
    Timestamp mergePosition(100, 0);
    auto stage = makeEvictionStage(ShowEndOfTransactionModeEnum::kRequired, &mergePosition);

    std::deque<GetNextResult> inputs;
    inputs.push_back(partialRecord(7, Timestamp(100, 1)));
    inputs.push_back(partialRecord(8, Timestamp(100, 2)));
    inputs.push_back(GetNextResult::makeEOF());
    auto mock = setSource(std::move(inputs), getExpCtx(), stage);
    stage->setMergePositionProvider_forTest([&] {
        return stage->numTrackedTransactions_forTest() == 2 ? Timestamp(701, 0) : Timestamp(100, 0);
    });

    const auto before = capturer.readInt64Counter(
        otel::metrics::MetricNames::
            kChangeStreamEndOfTransactionSynthesisTransactionsEvictedEntries);
    ASSERT_THROWS_CODE(
        stage->getNext(), DBException, ErrorCodes::ChangeStreamEndOfTransactionEvicted);
    // Both entries removed by the sweep are counted even though the stream fails.
    ASSERT_EQ(capturer.readInt64Counter(
                  otel::metrics::MetricNames::
                      kChangeStreamEndOfTransactionSynthesisTransactionsEvictedEntries),
              before + 2);
}

TEST_F(EndOfTransactionStageEvictionTest, RequiredEvictionLogsOnceWithTheOldestEntry) {
    Timestamp mergePosition(100, 0);
    auto stage = makeEvictionStage(ShowEndOfTransactionModeEnum::kRequired, &mergePosition);

    std::deque<GetNextResult> inputs;
    inputs.push_back(partialRecord(7, Timestamp(100, 1)));
    inputs.push_back(partialRecord(8, Timestamp(100, 2)));
    inputs.push_back(GetNextResult::makeEOF());
    auto mock = setSource(std::move(inputs), getExpCtx(), stage);

    // getNext() keeps pulling until a result is produced, so the merge position moves from inside
    // the provider once both entries are tracked; the sweep then evicts both at once.
    stage->setMergePositionProvider_forTest([&] {
        return stage->numTrackedTransactions_forTest() == 2 ? Timestamp(701, 0) : Timestamp(100, 0);
    });
    unittest::LogCaptureGuard logs;
    ASSERT_THROWS_CODE(
        stage->getNext(), DBException, ErrorCodes::ChangeStreamEndOfTransactionEvicted);
    logs.stop();
    // One line for the whole sweep, naming the oldest entry and counting the rest.
    ASSERT_EQ(logs.countBSONContainingSubset(
                  BSON("id" << 13963503 << "attr" << BSON("evictedCount" << 2))),
              1);
}

TEST_F(EndOfTransactionStageEvictionTest, WhenAvailableEvictionLogsOncePerSweep) {
    Timestamp mergePosition(100, 0);
    auto stage = makeEvictionStage(ShowEndOfTransactionModeEnum::kWhenAvailable, &mergePosition);

    std::deque<GetNextResult> inputs;
    inputs.push_back(partialRecord(7, Timestamp(100, 1)));
    inputs.push_back(partialRecord(8, Timestamp(100, 2)));
    inputs.push_back(GetNextResult::makeEOF());
    auto mock = setSource(std::move(inputs), getExpCtx(), stage);

    // getNext() keeps pulling until a result is produced, so the merge position moves from inside
    // the provider once both entries are tracked; the sweep then evicts both at once.
    unittest::LogCaptureGuard logs;
    stage->setMergePositionProvider_forTest([&] {
        return stage->numTrackedTransactions_forTest() == 2 ? Timestamp(701, 0) : Timestamp(100, 0);
    });
    ASSERT_TRUE(stage->getNext().isEOF());
    logs.stop();
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 0UL);
    ASSERT_EQ(logs.countBSONContainingSubset(BSON("id" << 13963504)), 1);
    ASSERT_EQ(logs.countBSONContainingSubset(
                  BSON("id" << 13963504 << "attr" << BSON("evictedCount" << 2))),
              1);
}

TEST_F(EndOfTransactionStageEvictionTest, MultipleEntriesWithTheSameTimestampAreAllEvicted) {
    Timestamp mergePosition(100, 0);
    auto stage = makeEvictionStage(ShowEndOfTransactionModeEnum::kWhenAvailable, &mergePosition);

    std::deque<GetNextResult> inputs;
    inputs.push_back(partialRecord(7, Timestamp(100, 1)));
    inputs.push_back(partialRecord(8, Timestamp(100, 1)));
    inputs.push_back(partialRecord(9, Timestamp(100, 1)));
    inputs.push_back(GetNextResult::makeEOF());
    auto mock = setSource(std::move(inputs), getExpCtx(), stage);

    stage->setMergePositionProvider_forTest([&] {
        return stage->numTrackedTransactions_forTest() == 3 ? Timestamp(701, 0) : Timestamp(100, 0);
    });
    ASSERT_TRUE(stage->getNext().isEOF());
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 0UL);
}

TEST_F(EndOfTransactionStageEvictionTest,
       MultipleEntriesWithDifferentTimestampsAreEvictedOldestFirstAndYoungerOnesKept) {
    otel::metrics::OtelMetricsCapturer capturer;
    Timestamp mergePosition(100, 0);
    auto stage = makeEvictionStage(ShowEndOfTransactionModeEnum::kWhenAvailable, &mergePosition);

    // With the default 600s delay and a merge position of 850s, the entries at 100s and 200s are
    // overdue, while the one at 650s is not.
    std::deque<GetNextResult> inputs;
    inputs.push_back(partialRecord(8, Timestamp(200, 1)));
    inputs.push_back(partialRecord(9, Timestamp(650, 1)));
    inputs.push_back(partialRecord(7, Timestamp(100, 1)));
    inputs.push_back(GetNextResult::makeEOF());
    auto mock = setSource(std::move(inputs), getExpCtx(), stage);

    boost::optional<long long> before;
    if (capturer.canReadMetrics()) {
        before = capturer.readInt64Counter(
            otel::metrics::MetricNames::
                kChangeStreamEndOfTransactionSynthesisTransactionsEvictedEntries);
    }
    unittest::LogCaptureGuard logs;
    stage->setMergePositionProvider_forTest([&] {
        return stage->numTrackedTransactions_forTest() == 3 ? Timestamp(850, 0) : Timestamp(100, 0);
    });
    ASSERT_TRUE(stage->getNext().isEOF());
    logs.stop();

    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 1UL);
    ASSERT_EQ(logs.countBSONContainingSubset(
                  BSON("id" << 13963504 << "attr" << BSON("evictedCount" << 2))),
              1);
    if (before) {
        ASSERT_EQ(capturer.readInt64Counter(
                      otel::metrics::MetricNames::
                          kChangeStreamEndOfTransactionSynthesisTransactionsEvictedEntries),
                  *before + 2);
    }
}

TEST_F(EndOfTransactionStageEvictionTest, EvictionLogSuppressorsSuppressAndExpire) {
    // Pin the verbosity so a normal-severity eviction log is captured while a suppressed Debug(2)
    // one is filtered out, independent of the verbosity the test binary was launched with.
    unittest::MinimumLoggedSeverityGuard severityGuard(logv2::LogComponent::kQuery,
                                                       logv2::LogSeverity::Info());
    unittest::LogCaptureGuard logs;

    // Each call tracks one partial record and evicts it in the same getNext() with a fixed merge
    // position, producing exactly one eviction-log call (subject to suppression).
    auto evictOne = [&](ShowEndOfTransactionModeEnum mode) {
        Timestamp mergePosition(701, 0);
        auto stage = makeEvictionStage(mode, &mergePosition);
        std::deque<GetNextResult> inputs;
        inputs.push_back(partialRecord(7, Timestamp(100, 1)));
        inputs.push_back(GetNextResult::makeEOF());
        auto mock = setSource(std::move(inputs), getExpCtx(), stage);
        if (mode == ShowEndOfTransactionModeEnum::kRequired) {
            ASSERT_THROWS_CODE(
                stage->getNext(), DBException, ErrorCodes::ChangeStreamEndOfTransactionEvicted);
        } else {
            ASSERT_TRUE(stage->getNext().isEOF());
        }
        ASSERT_EQ(stage->numTrackedTransactions_forTest(), 0UL);
    };

    const auto assertLogCount = [&](int id, size_t expected) {
        ASSERT_EQ(logs.countBSONContainingSubset(BSON("id" << id)), expected);
    };

    // Required: the fresh suppressor logs at Warning; a second eviction within the period is
    // suppressed to Debug(2); advancing past the period restores normal severity.
    evictOne(ShowEndOfTransactionModeEnum::kRequired);
    assertLogCount(13963503, 1);
    evictOne(ShowEndOfTransactionModeEnum::kRequired);
    assertLogCount(13963503, 1);
    _mockClock.advance(Seconds(2));
    evictOne(ShowEndOfTransactionModeEnum::kRequired);
    assertLogCount(13963503, 2);

    // whenAvailable: the same sequence exercises the other, independent suppressor.
    evictOne(ShowEndOfTransactionModeEnum::kWhenAvailable);
    assertLogCount(13963504, 1);
    evictOne(ShowEndOfTransactionModeEnum::kWhenAvailable);
    assertLogCount(13963504, 1);
    _mockClock.advance(Seconds(2));
    evictOne(ShowEndOfTransactionModeEnum::kWhenAvailable);
    assertLogCount(13963504, 2);

    logs.stop();
}

TEST_F(EndOfTransactionStageEvictionTest, DelayKnobOverrideIsHonored) {
    // With the default 600s delay an entry at 100s is kept at merge position 150s; a 1s delay
    // evicts it.
    unittest::ServerParameterGuard delay("internalChangeStreamEndOfTransactionEvictionDelaySeconds",
                                         1);
    Timestamp mergePosition(150, 0);
    auto stage = makeEvictionStage(ShowEndOfTransactionModeEnum::kWhenAvailable, &mergePosition);

    std::deque<GetNextResult> inputs;
    inputs.push_back(partialRecord(7, Timestamp(100, 1)));
    inputs.push_back(GetNextResult::makeEOF());
    auto mock = setSource(std::move(inputs), getExpCtx(), stage);

    ASSERT_TRUE(stage->getNext().isEOF());
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 0UL);
}

TEST_F(EndOfTransactionStageEvictionTest, LookbackRebuildDoesNotEvictEntryBelowResumePoint) {
    // A lookback rebuild resumes from T0 = (2000, 10) but scans from F = (1000, 1). The results
    // merger's high water mark is seeded at T0 while the records in [F, T0) are still being
    // delivered, so a record 1000s behind T0 must not look overdue (the delay is 600s) before its
    // other participant's record has had a chance to arrive. A 'required' stream would otherwise
    // fail.
    auto expCtx = getExpCtx();
    DocumentSourceChangeStreamSpec spec;
    spec.setStartAtOperationTime(Timestamp(2000, 10));
    spec.setBackfillingStartAtOperationTime(Timestamp(1000, 1));
    expCtx->setChangeStreamSpec(spec);

    Timestamp mergePosition(2000, 10);
    auto stage = makeEvictionStage(ShowEndOfTransactionModeEnum::kRequired, &mergePosition);

    std::deque<GetNextResult> inputs;
    inputs.push_back(partialRecord(7, Timestamp(1000, 1)));
    inputs.push_back(GetNextResult::makeEOF());
    auto mock = setSource(std::move(inputs), expCtx, stage);

    ASSERT_TRUE(stage->getNext().isEOF());
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 1UL);
}

TEST_F(EndOfTransactionStageEvictionTest, LookbackRebuildAgesEntriesFromTheResumePoint) {
    // The entry gets the full delay of oplog time past the resume point, not past its own record:
    // at merge position (2500, 0) it is only 500s past T0 and is kept; at (2700, 0) it is more than
    // 600s past T0 and is evicted.
    auto expCtx = getExpCtx();
    DocumentSourceChangeStreamSpec spec;
    spec.setStartAtOperationTime(Timestamp(2000, 10));
    spec.setBackfillingStartAtOperationTime(Timestamp(1000, 1));
    expCtx->setChangeStreamSpec(spec);

    Timestamp mergePosition(2500, 0);
    auto stage = makeEvictionStage(ShowEndOfTransactionModeEnum::kWhenAvailable, &mergePosition);

    std::deque<GetNextResult> inputs;
    inputs.push_back(partialRecord(7, Timestamp(1000, 1)));
    inputs.push_back(GetNextResult::makePauseExecution());
    inputs.push_back(GetNextResult::makePauseExecution());
    auto mock = setSource(std::move(inputs), expCtx, stage);

    ASSERT_TRUE(stage->getNext().isPaused());
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 1UL);

    mergePosition = Timestamp(2700, 0);
    ASSERT_TRUE(stage->getNext().isPaused());
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 0UL);
}

// A stream in 'ignoreRemovedShards' mode whose shard availability and progress are driven by the
// test.
class EndOfTransactionStageIgnoreRemovedShardsTest : public EndOfTransactionStageEvictionTest {
protected:
    boost::intrusive_ptr<ChangeStreamEndOfTransactionStage> makeIrsStage(
        ShowEndOfTransactionModeEnum mode) {
        auto spec = getExpCtx()->getChangeStreamSpec();
        ASSERT_TRUE(spec);
        spec->setIgnoreRemovedShards(true);
        getExpCtx()->setChangeStreamSpec(spec);
        auto stage = makeEvictionStage(mode, &progress);
        stage->setIsShardAvailableFn_forTest([this](const ShardId& shard) {
            ++availabilityReads;
            return available.contains(shard);
        });
        return stage;
    }

    // A record from 'shard' for a transaction whose participants are shardA, shardB and shardC.
    static GetNextResult threeShardRecord(std::string_view shard, Timestamp ts) {
        return GetNextResult::makeAdvancedControlDocument(makeAccountingControlEventForShards(
            testLsid().toBSON(), shard, ts, {"shardA", "shardB", "shardC"}));
    }

    // Reads the router-wide counters that these tests check, as deltas from construction.
    struct CounterDeltas {
        otel::metrics::OtelMetricsCapturer capturer;
        int64_t evictedBefore = 0;
        int64_t removedBefore = 0;
        int64_t emittedBefore = 0;

        bool canRead() {
            return capturer.canReadMetrics();
        }
        void reset() {
            if (!canRead()) {
                return;
            }
            evictedBefore = capturer.readInt64Counter(
                otel::metrics::MetricNames::
                    kChangeStreamEndOfTransactionSynthesisTransactionsEvictedEntries);
            removedBefore = capturer.readInt64Counter(
                otel::metrics::MetricNames::
                    kChangeStreamEndOfTransactionCompletedWithRemovedShards);
            emittedBefore = capturer.readInt64Counter(
                otel::metrics::MetricNames::kChangeStreamEventEndOfTransactionEmitted);
        }
        int64_t emitted() {
            return capturer.readInt64Counter(
                       otel::metrics::MetricNames::kChangeStreamEventEndOfTransactionEmitted) -
                emittedBefore;
        }
        int64_t evicted() {
            return capturer.readInt64Counter(
                       otel::metrics::MetricNames::
                           kChangeStreamEndOfTransactionSynthesisTransactionsEvictedEntries) -
                evictedBefore;
        }
        int64_t completedWithRemoved() {
            return capturer.readInt64Counter(
                       otel::metrics::MetricNames::
                           kChangeStreamEndOfTransactionCompletedWithRemovedShards) -
                removedBefore;
        }
    };

    Timestamp progress{100, 0};
    std::set<ShardId> available{ShardId("shardA"), ShardId("shardB"), ShardId("shardC")};
    int availabilityReads = 0;
};

TEST_F(EndOfTransactionStageIgnoreRemovedShardsTest, EvictsUnavailableButNotRemovedParticipant) {
    // Eviction is enabled in this mode: shardB is still a cluster member but never reports.
    CounterDeltas counters;
    counters.reset();
    auto stage = makeIrsStage(ShowEndOfTransactionModeEnum::kRequired);

    std::deque<GetNextResult> inputs;
    inputs.push_back(partialRecord(7, Timestamp(100, 1)));
    inputs.push_back(GetNextResult::makeEOF());
    auto mock = setSource(std::move(inputs), getExpCtx(), stage);

    progress = Timestamp(701, 0);
    ASSERT_THROWS_WITH_CHECK(stage->getNext(), DBException, [](const DBException& ex) {
        ASSERT_EQ(ex.code(), ErrorCodes::ChangeStreamEndOfTransactionEvicted);
        ASSERT_STRING_CONTAINS(ex.reason(), "missing shards: shardB");
    });
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 0UL);
    if (counters.canRead()) {
        ASSERT_EQ(counters.evicted(), 1);
        ASSERT_EQ(counters.completedWithRemoved(), 0);
    }
}

TEST_F(EndOfTransactionStageIgnoreRemovedShardsTest, RemovedParticipantCompletesBestEffort) {
    // shardB was removed before the record arrives, so shardA's record completes the transaction.
    available = {ShardId("shardA")};
    CounterDeltas counters;
    counters.reset();
    auto stage = makeIrsStage(ShowEndOfTransactionModeEnum::kRequired);

    std::deque<GetNextResult> inputs;
    inputs.push_back(partialRecord(7, Timestamp(100, 1)));
    inputs.push_back(GetNextResult::makeEOF());
    auto mock = setSource(std::move(inputs), getExpCtx(), stage);

    auto next = stage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_EQ(next.getDocument()["operationType"].getStringData(),
              DocumentSourceChangeStream::kEndOfTransactionOpType);
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 0UL);

    // Never evicted, however far the stream advances.
    progress = Timestamp(100000, 0);
    ASSERT_TRUE(stage->getNext().isEOF());
    if (counters.canRead()) {
        ASSERT_EQ(counters.completedWithRemoved(), 1);
        ASSERT_EQ(counters.evicted(), 0);
        ASSERT_EQ(counters.emitted(), 1);
    }
}

TEST_F(EndOfTransactionStageIgnoreRemovedShardsTest,
       RemovalLearnedMidTransactionCompletesAtLaterRecord) {
    // shardB is removed after shardA's record was tracked but before shardC's arrives: shardC's
    // record completes the transaction without shardB.
    CounterDeltas counters;
    counters.reset();
    auto stage = makeIrsStage(ShowEndOfTransactionModeEnum::kRequired);

    std::deque<GetNextResult> inputs;
    inputs.push_back(threeShardRecord("shardA", Timestamp(100, 1)));
    inputs.push_back(GetNextResult::makeEOF());
    auto mock = setSource(std::move(inputs), getExpCtx(), stage);
    ASSERT_TRUE(stage->getNext().isEOF());
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 1UL);

    available = {ShardId("shardA"), ShardId("shardC")};
    mock->push_back(threeShardRecord("shardC", Timestamp(100, 2)));
    auto next = stage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_EQ(next.getDocument()["operationType"].getStringData(),
              DocumentSourceChangeStream::kEndOfTransactionOpType);
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 0UL);
    if (counters.canRead()) {
        ASSERT_EQ(counters.completedWithRemoved(), 1);
        ASSERT_EQ(counters.emitted(), 1);
        ASSERT_EQ(counters.evicted(), 0);
    }
}

TEST_F(EndOfTransactionStageIgnoreRemovedShardsTest,
       AvailabilityIsConsultedOnlyForUnseenParticipants) {
    // A transaction whose participants all report never needs the availability; one that is still
    // waiting for a participant consults it once per record that leaves it incomplete.
    auto stage = makeIrsStage(ShowEndOfTransactionModeEnum::kRequired);

    std::deque<GetNextResult> inputs;
    inputs.push_back(partialRecord(7, Timestamp(100, 1)));
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEvent(testLsid().toBSON(), "shardB", Timestamp(100, 2), 7)));
    inputs.push_back(GetNextResult::makeEOF());
    auto mock = setSource(std::move(inputs), getExpCtx(), stage);

    ASSERT_TRUE(stage->getNext().isAdvanced());
    // Only shardA's record, which left shardB unseen, consulted it.
    ASSERT_EQ(availabilityReads, 1);
    ASSERT_TRUE(stage->getNext().isEOF());
}

// The tests below pin the behaviour for a participant that is removed while its transaction is
// already pending and no further record of that transaction arrives. The transaction is not
// re-evaluated when the removal is learned; it falls back to eviction.
// TODO SERVER-141617: re-evaluate pending transactions when a participant is removed, and update
// these tests.
TEST_F(EndOfTransactionStageIgnoreRemovedShardsTest,
       WhenAvailableEvictsPendingTransactionWhoseParticipantIsRemovedLater) {
    CounterDeltas counters;
    counters.reset();
    auto stage = makeIrsStage(ShowEndOfTransactionModeEnum::kWhenAvailable);

    std::deque<GetNextResult> inputs;
    inputs.push_back(partialRecord(7, Timestamp(100, 1)));
    inputs.push_back(GetNextResult::makeEOF());
    auto mock = setSource(std::move(inputs), getExpCtx(), stage);
    ASSERT_TRUE(stage->getNext().isEOF());
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 1UL);

    // shardB is removed. The next input passes through and the transaction keeps waiting.
    available = {ShardId("shardA")};
    mock->push_back(GetNextResult(Document(BSON("operationType" << "insert"))));
    auto next = stage->getNext();
    ASSERT_TRUE(next.isAdvanced());
    ASSERT_EQ(next.getDocument()["operationType"].getStringData(), "insert");
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 1UL);

    // Once overdue it is evicted: the event is never emitted.
    progress = Timestamp(701, 0);
    mock->push_back(GetNextResult::makeEOF());
    ASSERT_TRUE(stage->getNext().isEOF());
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 0UL);
    if (counters.canRead()) {
        ASSERT_EQ(counters.evicted(), 1);
        ASSERT_EQ(counters.completedWithRemoved(), 0);
        ASSERT_EQ(counters.emitted(), 0);
    }
}

TEST_F(EndOfTransactionStageIgnoreRemovedShardsTest,
       RequiredFailsOnPendingTransactionWhoseParticipantIsRemovedLater) {
    CounterDeltas counters;
    counters.reset();
    auto stage = makeIrsStage(ShowEndOfTransactionModeEnum::kRequired);

    std::deque<GetNextResult> inputs;
    inputs.push_back(partialRecord(7, Timestamp(100, 1)));
    inputs.push_back(GetNextResult::makeEOF());
    auto mock = setSource(std::move(inputs), getExpCtx(), stage);
    ASSERT_TRUE(stage->getNext().isEOF());

    available = {ShardId("shardA")};
    mock->push_back(GetNextResult::makeEOF());
    ASSERT_TRUE(stage->getNext().isEOF());
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 1UL);

    progress = Timestamp(701, 0);
    mock->push_back(GetNextResult::makeEOF());
    ASSERT_THROWS_CODE(
        stage->getNext(), DBException, ErrorCodes::ChangeStreamEndOfTransactionEvicted);
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 0UL);
    if (counters.canRead()) {
        ASSERT_EQ(counters.evicted(), 1);
        ASSERT_EQ(counters.completedWithRemoved(), 0);
        ASSERT_EQ(counters.emitted(), 0);
    }
}

TEST_F(EndOfTransactionStageEvictionTest, RequiredFailureDoesNotAdvanceTokenForCompletedEvent) {
    // One transaction completes in the same call in which another is found overdue. The stream
    // fails, so the completed event is never returned and must leave no emission side effects.
    Timestamp mergePosition(100, 0);
    auto stage = makeEvictionStage(ShowEndOfTransactionModeEnum::kRequired, &mergePosition);
    int pbrtAdvances = 0;
    stage->setPbrtAdvancer_forTest([&pbrtAdvances](const Document&) { ++pbrtAdvances; });

    std::deque<GetNextResult> inputs;
    // Transaction 8 is tracked first and stays incomplete.
    inputs.push_back(partialRecord(8, Timestamp(100, 1)));
    // Transaction 7 completes with its second record.
    inputs.push_back(partialRecord(7, Timestamp(690, 1)));
    inputs.push_back(GetNextResult::makeAdvancedControlDocument(
        makeAccountingControlEvent(testLsid().toBSON(), "shardB", Timestamp(690, 2), 7)));
    inputs.push_back(GetNextResult::makeEOF());
    auto mock = setSource(std::move(inputs), getExpCtx(), stage);

    // The merge position jumps past transaction 8's delay only when the completing record is
    // handled, which is the third sweep.
    int sweeps = 0;
    stage->setMergePositionProvider_forTest(
        [&sweeps] { return ++sweeps < 3 ? Timestamp(100, 0) : Timestamp(701, 0); });

    otel::metrics::OtelMetricsCapturer capturer;
    const auto emittedBefore = capturer.canReadMetrics()
        ? capturer.readInt64Counter(
              otel::metrics::MetricNames::kChangeStreamEventEndOfTransactionEmitted)
        : 0;

    ASSERT_THROWS_CODE(
        stage->getNext(), DBException, ErrorCodes::ChangeStreamEndOfTransactionEvicted);
    ASSERT_EQ(pbrtAdvances, 0);
    ASSERT_EQ(stage->numTrackedTransactions_forTest(), 0UL);
    if (capturer.canReadMetrics()) {
        ASSERT_EQ(capturer.readInt64Counter(
                      otel::metrics::MetricNames::kChangeStreamEventEndOfTransactionEmitted),
                  emittedBefore);
    }
}

}  // namespace mongo
