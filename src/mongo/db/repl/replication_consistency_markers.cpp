// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/repl/replication_consistency_markers.h"

#include "mongo/bson/bsonobjbuilder.h"

namespace mongo {
namespace repl {

ReplicationConsistencyMarkers::ReplicationConsistencyMarkers() {}
ReplicationConsistencyMarkers::~ReplicationConsistencyMarkers() {}

void RecordIdsGroupMembership::appendToBSON(BSONObjBuilder* builder) const {
    groupId.appendToBuilder(builder, kGroupIdFieldName);
    if (!foundingOpTime.isNull()) {
        foundingOpTime.append(kFoundingOpTimeFieldName, builder);
    }
}

}  // namespace repl
}  // namespace mongo
