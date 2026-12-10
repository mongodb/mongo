// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include <string_view>

namespace mongo::transport::proxy_protocol_test_util {

// Well-formed addresses in text form, shared by the PROXY protocol address tests.
inline constexpr std::string_view kWellFormedIpv4Addresses[] = {
    "1.1.1.1", "0.0.0.0", "255.255.255.255", "0.255.0.255", "127.0.1.1", "1.12.123.0"};

inline constexpr std::string_view kWellFormedIpv6Addresses[] = {
    "::",
    "::0000",
    "::0000:0000",
    "::0000:0000:0000",
    "::0000:0000:0000:0000",
    "::0000:0000:0000:0000:0000",
    "::0000:0000:0000:0000:0000:0000",
    "::0000:0000:0000:0000:0000:0000:0000",
    "0000:0000:0000:0000:0000:0000:0000::",
    "0000:0000:0000:0000:0000:0000::",
    "0000:0000:0000:0000:0000::",
    "0000:0000:0000:0000::",
    "0000:0000:0000::",
    "0000:0000::",
    "0000::",
    "0000::0000",
    "0000::0000:0000",
    "0000::0000:0000:0000",
    "0000::0000:0000:0000:0000",
    "0000::0000:0000:0000:0000:0000",
    "0000::0000:0000:0000:0000:0000:0000",
    "0000:0000:0000::0000:0000:0000",
    "0000:0000:0000::0000:0000",
    "0000:0000:0000:0000:0000:0000:0000:0000",
    "ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff",
    "ffff::",
    "0123:4567:89ab:cdef::",
    "::0123:4567:89ab:cdef",
    "0123:4567::89ab:cdef"};

}  // namespace mongo::transport::proxy_protocol_test_util
