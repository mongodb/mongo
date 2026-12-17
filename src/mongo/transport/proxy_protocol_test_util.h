// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/platform/endian.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace mongo::transport::proxy_protocol_test_util {

// The PROXY v2 version and command byte: version 2 in the high nibble, then the command.
inline constexpr uint8_t kProxyV2LocalCommand = 0x20;
inline constexpr uint8_t kProxyV2ProxyCommand = 0x21;

// The family byte of a LOCAL header, which has no address block.
inline constexpr uint8_t kProxyV2UnspecFamily = 0x00;

// The TLV type of a NOOP TLV.
inline constexpr uint8_t kProxyTlvTypeNoop = 0x04;

// Fixed addresses for the socket addresses TLV. The handoff and asio tests build the TLV from
// these and assert on the same addresses.
inline constexpr char kSocketAddrsPeerV4[] = "172.16.0.7";
inline constexpr char kSocketAddrsPeerV6[] = "2001:db8::7";
inline constexpr uint16_t kSocketAddrsPeerPort = 40000;

inline constexpr char kSocketAddrsListenerV4[] = "10.1.2.3";
inline constexpr char kSocketAddrsListenerV6[] = "fd00::3";
inline constexpr uint16_t kSocketAddrsListenerPort = 27018;

// The source and destination in the PROXY header's address block. They differ from the socket
// addresses TLV, as they do when a load balancer sits in front of the server.
inline constexpr char kAddrBlockSrcV4[] = "203.0.113.9";
inline constexpr char kAddrBlockSrcV6[] = "2001:db8::9";
inline constexpr uint16_t kAddrBlockSrcPort = 5555;

inline constexpr char kAddrBlockDstV4[] = "198.51.100.1";
inline constexpr char kAddrBlockDstV6[] = "2001:db8::1";
inline constexpr uint16_t kAddrBlockDstPort = 27017;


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

/** Appends an integer in network byte order. */
template <typename T>
void appendBigEndian(std::vector<uint8_t>& out, T value) {
    const T big = endian::nativeToBig(value);
    const auto* bytes = reinterpret_cast<const uint8_t*>(&big);
    out.insert(out.end(), bytes, bytes + sizeof(T));
}

/** Returns a TLV with the given type and value. The length is written in network byte order. */
std::vector<uint8_t> makeTlv(uint8_t type, const std::vector<uint8_t>& value);

/**
 * Returns the address block of a PROXY v2 header for the given source and destination addresses
 * and ports. Both addresses must be the same IP version. The family byte is not included.
 */
std::vector<uint8_t> makeAddressBlock(const std::string& srcAddr,
                                      uint16_t srcPort,
                                      const std::string& dstAddr,
                                      uint16_t dstPort);

/**
 * Returns the value of a socket addresses TLV for the given peer and listener addresses and
 * ports. Both addresses must be the same IP version. The value is IPv6 if the addresses are IPv6,
 * and IPv4 otherwise. The scope ids are written only for IPv6.
 */
std::vector<uint8_t> makeSocketAddrsTlvValue(const std::string& peerAddr,
                                             uint16_t peerPort,
                                             const std::string& listenerAddr,
                                             uint16_t listenerPort,
                                             uint32_t peerScopeId = 0,
                                             uint32_t listenerScopeId = 0);

/** The socket addresses TLV value for kSocketAddrsPeerV4 and kSocketAddrsListenerV4, over IPv4. */
std::vector<uint8_t> makeTestIpv4SocketAddrsValue();

/**
 * The socket addresses TLV value for kSocketAddrsPeerV6 and kSocketAddrsListenerV6, with zero scope
 * IDs.
 */
std::vector<uint8_t> makeTestIpv6SocketAddrsValue();

}  // namespace mongo::transport::proxy_protocol_test_util
