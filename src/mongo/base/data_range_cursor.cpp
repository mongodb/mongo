// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/base/data_range_cursor.h"

#include <fmt/format.h>

namespace mongo {
namespace {
std::string makeReason(size_t advance, size_t length, std::ptrdiff_t offset) {
    return fmt::format(
        "Invalid advance ({}) past end of buffer[{}] at offset: {}", advance, length, offset);
}
}  // namespace

std::string ConstDataRangeCursor::_makeAdvanceError(size_t advance) const {
    return makeReason(advance, length(), _debug_offset);
}

std::string DataRangeCursor::_makeAdvanceError(size_t advance) const {
    return makeReason(advance, length(), _debug_offset);
}

void ConstDataRangeCursor::_throwAdvanceError(size_t advance) const {
    uasserted(ErrorCodes::Overflow, _makeAdvanceError(advance));
}

void DataRangeCursor::_throwAdvanceError(size_t advance) const {
    uasserted(ErrorCodes::Overflow, _makeAdvanceError(advance));
}

}  // namespace mongo
