// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0
#include "mongo/db/extension/host_connector/adapter/logger_adapter.h"

#include "mongo/db/extension/shared/tests/negotiable_versions.h"
#include "mongo/unittest/unittest.h"

namespace mongo::extension::host_connector {
namespace {

template <typename Version>
class LoggerAdapterTypedTest : public unittest::Test {};
TYPED_TEST_SUITE(LoggerAdapterTypedTest, NegotiableVersions);

TYPED_TEST(LoggerAdapterTypedTest, vendsItsOwnInstance) {
    constexpr uint32_t kPacked = TypeParam::value;
    const auto capability = CapabilityVersion::fromPackedValue(kPacked);

    auto* const vended = getLogger(capability);
    ASSERT_TRUE(vended == LoggerAdapter<kPacked>::getInstancePtrForTest()) << capability.toString();
    ASSERT_TRUE(vended == getLogger(capability)) << capability.toString();
}

}  // namespace
}  // namespace mongo::extension::host_connector
