// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/ce/sampling/fetch_and_persist_sample_task.h"

#include "mongo/db/namespace_string.h"
#include "mongo/db/query/compiler/ce/sampling/sampling_test_utils.h"
#include "mongo/unittest/unittest.h"

namespace mongo::ce {
namespace {

TEST(FetchAndPersistSampleTaskTest, PersistsARandomSampleOfWholeDocumentsOfTheRequestedSize) {
    const auto nss = NamespaceString::createNamespaceString_forTest("TestDB", "TestColl");
    const FetchAndPersistSampleTask task(nss, /*requestedSampleSize=*/50);
    ASSERT_THAT(task.spec(), IsSamplePersistenceSpec(nss, /*requestedSampleSize=*/50));
}

}  // namespace
}  // namespace mongo::ce
