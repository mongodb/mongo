// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/optimizer/join/join_predicate.h"

#include "mongo/util/assert_util.h"

namespace mongo {

namespace {
std::string opToString(QSNJoinPredicate::ComparisonOp op) {
    switch (op) {
        case QSNJoinPredicate::ComparisonOp::Eq:
            return "=";
        case QSNJoinPredicate::ComparisonOp::ExprEq:
            return "$=";
    }
    MONGO_UNREACHABLE_TASSERT(11083901);
}

std::string prefixedPath(const boost::optional<FieldPath>& prefix, const FieldPath& field) {
    // Only used for display, so join as strings: the result may be deeper than a FieldPath allows.
    return prefix ? FieldPath::getFullyQualifiedPath(prefix->fullPath(), field.fullPath())
                  : field.fullPath();
}
}  // namespace

std::string QSNJoinPredicate::toString(const boost::optional<FieldPath>& leftPrefix,
                                       const boost::optional<FieldPath>& rightPrefix) const {
    return str::stream() << prefixedPath(leftPrefix, leftField) << " " << opToString(op) << " "
                         << prefixedPath(rightPrefix, rightField);
}
}  // namespace mongo
