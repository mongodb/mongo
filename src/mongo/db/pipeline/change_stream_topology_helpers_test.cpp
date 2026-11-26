// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/pipeline/change_stream_topology_helpers.h"

#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/pipeline/document_source_change_stream.h"
#include "mongo/db/pipeline/document_source_change_stream_gen.h"
#include "mongo/unittest/unittest.h"

namespace mongo {
namespace {

using change_stream::topology_helpers::commandCarriesBackfillingStartAtOperationTime;
using change_stream::topology_helpers::replaceResumeTokenAndVersionInCommand;

// A shard joining the open stream must not inherit the backfill point: it scans from its own resume
// point.
TEST(ChangeStreamTopologyHelpersTest, NewShardDropsInheritedBackfillingStartAtOperationTime) {
    const BSONObj originalAggregateCommand = BSON(
        "aggregate" << "test" << "pipeline"
                    << BSON_ARRAY(BSON("$changeStream" << BSON("startAtOperationTime"
                                                               << Timestamp(200, 1)
                                                               << "backfillingStartAtOperationTime"
                                                               << Timestamp(100, 1)))));

    const Document resumeToken{BSON("token" << 1)};

    const auto backfillingField =
        DocumentSourceChangeStreamSpec::kBackfillingStartAtOperationTimeFieldName;

    // The stream's own cursor set keeps the backfill point.
    {
        const auto command = replaceResumeTokenAndVersionInCommand(
            resumeToken, originalAggregateCommand, boost::none, /* isNewShard */ false);
        const auto spec =
            command["pipeline"].Array()[0][DocumentSourceChangeStream::kStageName].Obj();
        ASSERT_TRUE(spec.hasField(backfillingField));
    }

    // A shard that joins later must not inherit it.
    {
        const auto command = replaceResumeTokenAndVersionInCommand(
            resumeToken, originalAggregateCommand, boost::none, /* isNewShard */ true);
        const auto spec =
            command["pipeline"].Array()[0][DocumentSourceChangeStream::kStageName].Obj();
        ASSERT_FALSE(spec.hasField(backfillingField));
        // The new shard still starts from its own resume token.
        ASSERT_TRUE(spec.hasField(DocumentSourceChangeStreamSpec::kStartAfterFieldName));
    }
}

// The re-authorization check must read the command being parsed: parsing a new-shard command
// overwrites the shared expression context spec with a stripped copy.
TEST(ChangeStreamTopologyHelpersTest, BackfillingFieldPresenceIsReadFromTheCommand) {
    const BSONObj rebuiltCommand = BSON(
        "aggregate" << "test" << "pipeline"
                    << BSON_ARRAY(BSON("$changeStream" << BSON("startAtOperationTime"
                                                               << Timestamp(200, 1)
                                                               << "backfillingStartAtOperationTime"
                                                               << Timestamp(100, 1)))));

    const BSONObj plainCommand =
        BSON("aggregate" << "test" << "pipeline"
                         << BSON_ARRAY(BSON("$changeStream"
                                            << BSON("startAtOperationTime" << Timestamp(200, 1)))));

    const Document resumeToken{BSON("token" << 1)};

    // A rebuilt stream's own cursor set keeps the field, so it must be re-authorized.
    const auto ownSetCommand = replaceResumeTokenAndVersionInCommand(
        resumeToken, rebuiltCommand, boost::none, /* isNewShard */ false);
    ASSERT_TRUE(commandCarriesBackfillingStartAtOperationTime(ownSetCommand));

    // A shard that joins later drops it, so no re-authorization is needed.
    const auto newShardCommand = replaceResumeTokenAndVersionInCommand(
        resumeToken, rebuiltCommand, boost::none, /* isNewShard */ true);
    ASSERT_FALSE(commandCarriesBackfillingStartAtOperationTime(newShardCommand));

    const auto plainOwnSetCommand = replaceResumeTokenAndVersionInCommand(
        resumeToken, plainCommand, boost::none, /* isNewShard */ false);
    ASSERT_FALSE(commandCarriesBackfillingStartAtOperationTime(plainOwnSetCommand));
}

}  // namespace
}  // namespace mongo
