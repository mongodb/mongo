// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/timestamp.h"
#include "mongo/db/commands/set_feature_compatibility_version_steps/fcv_step.h"
#include "mongo/db/dbdirectclient.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/query/write_ops/write_ops.h"
#include "mongo/db/query/write_ops/write_ops_gen.h"
#include "mongo/db/repl/member_state.h"
#include "mongo/db/repl/replication_coordinator.h"
#include "mongo/db/server_parameter.h"
#include "mongo/db/service_context_d_test_fixture.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/version/releases.h"

namespace mongo {
namespace {

// (Generic FCV reference): cwspTestNeedsLatestFCV tracks the latest FCV of each binary.
constexpr auto kLatest = multiversion::GenericFCV::kLatest;
constexpr auto kLastLTS = multiversion::GenericFCV::kLastLTS;

using ClusterParameterCleanupFCVStepTest = ServiceContextMongoDTest;

TEST_F(ClusterParameterCleanupFCVStepTest, DeletesOnlyParametersThatLoseSupport) {
    const auto& nss = NamespaceString::kClusterParametersNamespace;
    constexpr auto kRetainedName = "defaultMaxTimeMS";
    const auto gatedDoc = BSON("_id" << "cwspTestNeedsLatestFCV" << "clusterParameterTime"
                                     << Timestamp(1, 1) << "intData" << 42);
    const auto retainedDoc = BSON("_id" << kRetainedName << "clusterParameterTime"
                                        << Timestamp(1, 1) << "readOperations" << 60000);
    const auto gatedFilter = gatedDoc["_id"].wrap();
    const auto retainedFilter = retainedDoc["_id"].wrap();

    const auto* retained = ServerParameterSet::getClusterParameterSet()->get(kRetainedName);
    ASSERT_TRUE(retained->isEnabledOnVersion(kLatest));
    ASSERT_TRUE(retained->isEnabledOnVersion(kLastLTS));

    auto* replCoord = repl::ReplicationCoordinator::get(getServiceContext());
    ASSERT_OK(replCoord->setFollowerMode(repl::MemberState::RS_PRIMARY));
    auto opCtx = makeOperationContext();
    DBDirectClient client(opCtx.get());
    write_ops::InsertCommandRequest insert(nss, {gatedDoc, retainedDoc});
    const auto reply = write_ops::checkWriteErrors(client.insert(insert));
    ASSERT_EQ(reply.getN(), 2);

    // The gated parameter is already disabled at the original FCV, so it isn't cleaned up.
    auto& steps = FCVStepRegistry::get(getServiceContext());
    steps.internalServerCleanupForDowngrade(opCtx.get(), kLastLTS, kLastLTS);
    ASSERT_BSONOBJ_EQ(client.findOne(nss, gatedFilter), gatedDoc);
    ASSERT_BSONOBJ_EQ(client.findOne(nss, retainedFilter), retainedDoc);

    steps.internalServerCleanupForDowngrade(opCtx.get(), kLatest, kLastLTS);
    ASSERT_TRUE(client.findOne(nss, gatedFilter).isEmpty());
    ASSERT_BSONOBJ_EQ(client.findOne(nss, retainedFilter), retainedDoc);

    // Retrying after the gated document is gone leaves the retained document untouched.
    steps.internalServerCleanupForDowngrade(opCtx.get(), kLatest, kLastLTS);
    ASSERT_TRUE(client.findOne(nss, gatedFilter).isEmpty());
    ASSERT_BSONOBJ_EQ(client.findOne(nss, retainedFilter), retainedDoc);
}

}  // namespace
}  // namespace mongo
