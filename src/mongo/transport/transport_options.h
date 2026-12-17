// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/base/status.h"

namespace mongo::transport {
Status onUpdateEstablishmentRefreshRate(int32_t newValue);

Status onUpdateEstablishmentBurstCapacitySecs(double newValue);

Status onUpdateEstablishmentMaxQueueDepth(int32_t newValue);

/**
 * The modes of the proxyUnixSocketSocketAddrsTlvMode server parameter.
 */
enum class SocketAddrsTlvMode : int32_t {
    kIgnore = 0,
    kPrefer = 1,
    kRequire = 2,
};

// The values of the proxyUnixSocketSocketAddrsTlvMode server parameter, one per mode.
inline constexpr std::string_view kSocketAddrsTlvModeIgnoreName = "ignore";
inline constexpr std::string_view kSocketAddrsTlvModePreferName = "prefer";
inline constexpr std::string_view kSocketAddrsTlvModeRequireName = "require";

/**
 * Returns the name of the mode as it is written in the proxyUnixSocketSocketAddrsTlvMode server
 * parameter.
 */
std::string_view toString(SocketAddrsTlvMode mode);

/**
 * Validates a value of the proxyUnixSocketSocketAddrsTlvMode server parameter. Returns BadValue
 * if the value is not "ignore", "prefer" or "require".
 */
Status validateProxyUnixSocketSocketAddrsTlvMode(std::string_view mode);

/**
 * Returns the current value of the proxyUnixSocketSocketAddrsTlvMode server parameter.
 */
SocketAddrsTlvMode getProxyUnixSocketSocketAddrsTlvMode();
}  // namespace mongo::transport
