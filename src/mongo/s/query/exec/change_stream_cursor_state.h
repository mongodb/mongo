// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/bson/bsonobj.h"
#include "mongo/db/pipeline/resume_token.h"
#include "mongo/util/modules.h"

#include <boost/optional.hpp>

namespace mongo::change_stream {

/**
 * Per-cursor change stream state the router keeps. It currently holds the state needed to rebuild a
 * change stream in place after an end-of-transaction backfill kickback. Held on the cursor so it
 * survives across getMores.
 *
 * Kept in a change streams-owned header so the generic router cursor does not carry
 * change-stream-specific state.
 */
struct [[MONGO_MOD_PUBLIC]] ChangeStreamState {
    // The unredacted originating command. The diagnostic copy on the cursor params may have been
    // redacted (its pipeline stripped), which cannot be re-run, so the rebuild uses this copy.
    BSONObj originatingCommand;

    // Number of end-of-transaction backfill rebuilds performed so far, preserved across a
    // transparent rebuild and bounded by 'changeStreamEndOfTransactionMaxRebuilds'.
    int rebuildCount = 0;

    // The resume token handed to the consumer with the most recent batch, kept in parsed form so
    // the monotonic check does not re-decode it on every getMore. Unlike the merger's live token,
    // it excludes events held back in the stash, so it is the correct suppression point when the
    // stream is rebuilt after an end-of-transaction lookback. Reconstruct the resume token BSON
    // with 'ResumeToken(data).toBSON()' when seeding a rebuild; 'ResumeTokenData::toBSON()' is only
    // a debug representation and must not be used as a resume token.
    boost::optional<ResumeTokenData> resumeToken;

    /**
     * Advances the rebuild suppression point to 'token', moving it only forward. A rebuild closing
     * with an empty batch can report a token at the consumer's position but never one that sorts
     * before it; ignoring such a token keeps a later rebuild from replaying processed events.
     */
    void advanceResumeToken(const BSONObj& token);
};

}  // namespace mongo::change_stream
