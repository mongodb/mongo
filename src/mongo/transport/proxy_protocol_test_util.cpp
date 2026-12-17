// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/transport/proxy_protocol_test_util.h"

#include "mongo/transport/proxy_protocol_header_parser.h"
#include "mongo/util/assert_util.h"

#include <boost/asio/ip/address.hpp>

namespace mongo::transport::proxy_protocol_test_util {
namespace {

/** Appends the bytes of an IPv4 or IPv6 address, in network byte order. */
void appendIp(std::vector<uint8_t>& out, const boost::asio::ip::address& addr) {
    const auto append = [&out](const auto& bytes) {
        out.insert(out.end(), bytes.begin(), bytes.end());
    };
    if (addr.is_v6()) {
        append(addr.to_v6().to_bytes());
    } else {
        append(addr.to_v4().to_bytes());
    }
}

/**
 * Appends the two addresses, then the two ports, in the layout shared by the PROXY v2 address
 * block and the socket addresses TLV. Both addresses must be the same IP version.
 */
void appendAddrsAndPorts(std::vector<uint8_t>& out,
                         const std::string& firstAddr,
                         uint16_t firstPort,
                         const std::string& secondAddr,
                         uint16_t secondPort) {
    const auto first = boost::asio::ip::make_address(firstAddr);
    const auto second = boost::asio::ip::make_address(secondAddr);
    invariant(first.is_v6() == second.is_v6(), "addresses must be the same IP version");

    appendIp(out, first);
    appendIp(out, second);
    appendBigEndian(out, firstPort);
    appendBigEndian(out, secondPort);
}

}  // namespace

std::vector<uint8_t> makeTlv(uint8_t type, const std::vector<uint8_t>& value) {
    std::vector<uint8_t> tlv = {type};
    appendBigEndian(tlv, static_cast<uint16_t>(value.size()));
    tlv.insert(tlv.end(), value.begin(), value.end());
    return tlv;
}

std::vector<uint8_t> makeAddressBlock(const std::string& srcAddr,
                                      uint16_t srcPort,
                                      const std::string& dstAddr,
                                      uint16_t dstPort) {
    std::vector<uint8_t> block;
    appendAddrsAndPorts(block, srcAddr, srcPort, dstAddr, dstPort);
    return block;
}

std::vector<uint8_t> makeSocketAddrsTlvValue(const std::string& peerAddr,
                                             uint16_t peerPort,
                                             const std::string& listenerAddr,
                                             uint16_t listenerPort,
                                             uint32_t peerScopeId,
                                             uint32_t listenerScopeId) {
    const bool isV6 = boost::asio::ip::make_address(peerAddr).is_v6();

    std::vector<uint8_t> value = {isV6 ? proxy_protocol_details::kTcpOverIpv6
                                       : proxy_protocol_details::kTcpOverIpv4};
    appendAddrsAndPorts(value, peerAddr, peerPort, listenerAddr, listenerPort);
    if (isV6) {
        appendBigEndian(value, peerScopeId);
        appendBigEndian(value, listenerScopeId);
    }
    return value;
}

std::vector<uint8_t> makeTestIpv4SocketAddrsValue() {
    return makeSocketAddrsTlvValue(
        kSocketAddrsPeerV4, kSocketAddrsPeerPort, kSocketAddrsListenerV4, kSocketAddrsListenerPort);
}

std::vector<uint8_t> makeTestIpv6SocketAddrsValue() {
    return makeSocketAddrsTlvValue(
        kSocketAddrsPeerV6, kSocketAddrsPeerPort, kSocketAddrsListenerV6, kSocketAddrsListenerPort);
}

}  // namespace mongo::transport::proxy_protocol_test_util
