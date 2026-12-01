// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/s/query/exec/change_stream_cursor_state.h"

#include "mongo/db/pipeline/resume_token.h"

#include <compare>
#include <utility>

#include <boost/none.hpp>

namespace mongo::change_stream {

void ChangeStreamState::advanceResumeToken(const BSONObj& token) {
    // The suppression point must only move forward: it is the consumer's reached position. A
    // rebuild closing with an empty batch can report a token at that position but never one that
    // sorts before it; ignoring such a token keeps a later rebuild from replaying processed events.
    if (token.isEmpty()) {
        resumeToken = boost::none;
        return;
    }
    auto tokenData = ResumeToken::parse(token).getData();
    if (resumeToken &&
        tokenData.compareStreamPosition(*resumeToken).ordering == std::partial_ordering::less) {
        return;
    }
    resumeToken = std::move(tokenData);
}

}  // namespace mongo::change_stream
