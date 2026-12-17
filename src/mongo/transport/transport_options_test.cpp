// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/transport/transport_options.h"

#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/server_parameter.h"
#include "mongo/transport/transport_options_gen.h"
#include "mongo/unittest/assert.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"

namespace mongo::transport {
namespace {

constexpr char kParameterName[] = "proxyUnixSocketSocketAddrsTlvMode";

TEST(ProxyUnixSocketSocketAddrsTlvModeTest, ToStringReturnsTheParameterValue) {
    ASSERT_EQ(toString(SocketAddrsTlvMode::kIgnore), "ignore");
    ASSERT_EQ(toString(SocketAddrsTlvMode::kPrefer), "prefer");
    ASSERT_EQ(toString(SocketAddrsTlvMode::kRequire), "require");
}

TEST(ProxyUnixSocketSocketAddrsTlvModeTest, ValidatorAcceptsEachMode) {
    ASSERT_OK(validateProxyUnixSocketSocketAddrsTlvMode("ignore"));
    ASSERT_OK(validateProxyUnixSocketSocketAddrsTlvMode("prefer"));
    ASSERT_OK(validateProxyUnixSocketSocketAddrsTlvMode("require"));
}

TEST(ProxyUnixSocketSocketAddrsTlvModeTest, ValidatorRejectsOtherValues) {
    for (const auto* value : {"", "use", "Prefer", "preferred", "true"}) {
        ASSERT_EQ(validateProxyUnixSocketSocketAddrsTlvMode(value).code(), ErrorCodes::BadValue)
            << value;
    }
}

TEST(ProxyUnixSocketSocketAddrsTlvModeTest, DefaultsToPrefer) {
    ASSERT(getProxyUnixSocketSocketAddrsTlvMode() == SocketAddrsTlvMode::kPrefer);
}

TEST(ProxyUnixSocketSocketAddrsTlvModeTest, SettingTheParameterChangesTheMode) {
    {
        unittest::ServerParameterGuard guard{kParameterName, "require"};
        ASSERT(getProxyUnixSocketSocketAddrsTlvMode() == SocketAddrsTlvMode::kRequire);
    }
    {
        unittest::ServerParameterGuard guard{kParameterName, "ignore"};
        ASSERT(getProxyUnixSocketSocketAddrsTlvMode() == SocketAddrsTlvMode::kIgnore);
    }
    // The guard restores the default.
    ASSERT(getProxyUnixSocketSocketAddrsTlvMode() == SocketAddrsTlvMode::kPrefer);
}

TEST(ProxyUnixSocketSocketAddrsTlvModeTest, SettingAnInvalidValueFailsAndKeepsTheMode) {
    unittest::ServerParameterGuard guard{kParameterName, "require"};
    auto* param = ServerParameterSet::getNodeParameterSet()->get(kParameterName);
    const auto invalid = BSON("" << "invalid");
    ASSERT_EQ(param->set(invalid.firstElement()).code(), ErrorCodes::BadValue);
    ASSERT(getProxyUnixSocketSocketAddrsTlvMode() == SocketAddrsTlvMode::kRequire);
}

}  // namespace
}  // namespace mongo::transport
