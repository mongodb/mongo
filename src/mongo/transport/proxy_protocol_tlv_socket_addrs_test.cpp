// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/transport/proxy_protocol_header_parser.h"
#include "mongo/transport/proxy_protocol_test_util.h"
#include "mongo/transport/proxy_protocol_tlv_extraction.h"
#include "mongo/unittest/assert.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"

#include <array>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

namespace mongo::transport {
namespace {

// The addresses in the TLVs, in network byte order. The expected text is derived from these with
// inet_ntop, so the assertions do not repeat the address literals.
constexpr std::array<uint8_t, 4> kPeerIpv4{172, 16, 0, 7};
constexpr std::array<uint8_t, 4> kListenerIpv4{10, 1, 2, 3};
constexpr std::array<uint8_t, 16> kPeerIpv6{
    0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x07};
constexpr std::array<uint8_t, 16> kListenerIpv6{
    0xfd, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x03};

// Ports are in network byte order: 40000 is 0x9C40 and 27018 is 0x698A.
constexpr uint16_t kPeerPort = 40000;
constexpr uint16_t kListenerPort = 27018;

std::string bytes(std::initializer_list<uint8_t> list) {
    return std::string(list.begin(), list.end());
}

template <size_t N>
void appendBytes(std::string& out, const std::array<uint8_t, N>& in) {
    out.append(in.begin(), in.end());
}

/** Returns a 16-bit port in network byte order, as the TLV layout requires. */
constexpr std::array<uint8_t, 2> bigEndian16(uint16_t v) {
    return {static_cast<uint8_t>(v >> 8), static_cast<uint8_t>(v & 0xFF)};
}

/** Returns the text form of an address, as SockAddr::getAddr() reports it. */
std::string textOf(int family, const void* addr) {
    char text[INET6_ADDRSTRLEN];
    invariant(inet_ntop(family, addr, text, sizeof(text)));
    return text;
}

/** Returns the text form of an IPv4 address given as its 4 bytes. */
std::string ipv4Text(const std::array<uint8_t, 4>& addr) {
    return textOf(AF_INET, addr.data());
}

/** Returns the text form of an IPv6 address given as its 16 bytes. */
std::string ipv6Text(const std::array<uint8_t, 16>& addr) {
    return textOf(AF_INET6, addr.data());
}

/** Parses `text` as an address of `family`, writing its bytes to `out`. */
void addrFromText(int family, std::string_view text, void* out) {
    const std::string s(text);
    ASSERT_EQ(inet_pton(family, s.c_str(), out), 1) << text;
}

/** Returns a well-formed TLV value for the IPv4 peer and the IPv4 listener. */
std::string ipv4Value(const std::array<uint8_t, 4>& peer = kPeerIpv4) {
    std::string value = bytes({proxy_protocol_details::kTcpOverIpv4});
    appendBytes(value, peer);
    appendBytes(value, kListenerIpv4);
    appendBytes(value, bigEndian16(kPeerPort));
    appendBytes(value, bigEndian16(kListenerPort));
    return value;
}

/**
 * Returns a well-formed TLV value for the IPv6 peer and the IPv6 listener. The big-endian peer and
 * listener scope ids follow the ports.
 */
std::string ipv6Value(std::vector<uint8_t> scopeIds = {0, 0, 0, 0, 0, 0, 0, 0},
                      const std::array<uint8_t, 16>& peer = kPeerIpv6) {
    std::string value = bytes({proxy_protocol_details::kTcpOverIpv6});
    appendBytes(value, peer);
    appendBytes(value, kListenerIpv6);
    appendBytes(value, bigEndian16(kPeerPort));
    appendBytes(value, bigEndian16(kListenerPort));
    value.append(scopeIds.begin(), scopeIds.end());
    return value;
}

ParserResults resultsWithSocketAddrs(std::string value) {
    ParserResults results;
    results.tlvs.push_back({kProxyProtocolTypeSocketAddrs, std::move(value)});
    return results;
}

/**
 * Without the socket addresses TLV there is nothing to parse, whatever other TLVs the header has,
 * and that is not an error: callers decide what a missing one means.
 */
TEST(ParseSocketAddrsTlvTest, ReturnsNoneWithoutTheTlv) {
    ASSERT_FALSE(parseSocketAddrsTlv(ParserResults{}));

    ParserResults results;
    results.tlvs.push_back({kProxyProtocolTypeAuthority, "my.mongodb.com"});
    results.tlvs.push_back({0x04, std::string(1, '\0')});  // PP2_TYPE_NOOP
    ASSERT_FALSE(parseSocketAddrsTlv(results));
}

/** An IPv4 TLV yields the peer and the listener, with their addresses and ports. */
TEST(ParseSocketAddrsTlvTest, ParsesIpv4) {
    const auto addrs = parseSocketAddrsTlv(resultsWithSocketAddrs(ipv4Value()));
    ASSERT_TRUE(addrs);

    ASSERT_EQ(addrs->peer.getType(), AF_INET);
    ASSERT_EQ(addrs->peer.getAddr(), ipv4Text(kPeerIpv4));
    ASSERT_EQ(addrs->peer.getPort(), kPeerPort);

    ASSERT_EQ(addrs->listener.getType(), AF_INET);
    ASSERT_EQ(addrs->listener.getAddr(), ipv4Text(kListenerIpv4));
    ASSERT_EQ(addrs->listener.getPort(), kListenerPort);
}

/** An IPv6 TLV yields the peer and the listener, with their addresses and ports. */
TEST(ParseSocketAddrsTlvTest, ParsesIpv6) {
    const auto addrs = parseSocketAddrsTlv(resultsWithSocketAddrs(ipv6Value()));
    ASSERT_TRUE(addrs);

    ASSERT_EQ(addrs->peer.getType(), AF_INET6);
    ASSERT_EQ(addrs->peer.getAddr(), ipv6Text(kPeerIpv6));
    ASSERT_EQ(addrs->peer.getPort(), kPeerPort);

    ASSERT_EQ(addrs->listener.getType(), AF_INET6);
    ASSERT_EQ(addrs->listener.getAddr(), ipv6Text(kListenerIpv6));
    ASSERT_EQ(addrs->listener.getPort(), kListenerPort);
}

/**
 * The scope ids of an IPv6 TLV, peer first and big-endian, are applied to the addresses. getAddr()
 * shows a nonzero scope as a % suffix.
 */
TEST(ParseSocketAddrsTlvTest, ParsesIpv6ScopeIds) {
    const auto addrs =
        parseSocketAddrsTlv(resultsWithSocketAddrs(ipv6Value({0, 0, 0, 2, 0, 0, 0, 3})));
    ASSERT_TRUE(addrs);

    const auto scopeId = [](const SockAddr& addr) {
        return reinterpret_cast<const sockaddr_in6*>(addr.raw())->sin6_scope_id;
    };
    ASSERT_EQ(scopeId(addrs->peer), 2u);
    ASSERT_EQ(scopeId(addrs->listener), 3u);
    ASSERT_NE(addrs->peer.getAddr().find('%'), std::string::npos);
}

/**
 * The TLV is found among other top-level TLVs, wherever it is, and the SSL TLVs, which are kept
 * separately, do not matter.
 */
TEST(ParseSocketAddrsTlvTest, FindsTheTlvAmongOthers) {
    ParserResults results;
    results.tlvs.push_back({kProxyProtocolTypeAuthority, "my.mongodb.com"});
    results.tlvs.push_back({kProxyProtocolTypeSocketAddrs, ipv4Value()});
    results.tlvs.push_back({0x04, std::string(1, '\0')});  // PP2_TYPE_NOOP
    results.sslTlvs = ProxiedSSLData{};

    const auto addrs = parseSocketAddrsTlv(results);
    ASSERT_TRUE(addrs);
    ASSERT_EQ(addrs->peer.getAddr(), ipv4Text(kPeerIpv4));
    ASSERT_EQ(addrs->listener.getAddr(), ipv4Text(kListenerIpv4));
}

/**
 * Each well-formed IPv4 address from ProxyProtocolHeaderParser.WellFormedIpv4Addresses is parsed
 * back to the same address from a TLV.
 */
TEST(ParseSocketAddrsTlvTest, WellFormedIpv4Addresses) {
    for (const auto& text : proxy_protocol_test_util::kWellFormedIpv4Addresses) {
        std::array<uint8_t, 4> peer{};
        addrFromText(AF_INET, text, peer.data());
        const auto addrs = parseSocketAddrsTlv(resultsWithSocketAddrs(ipv4Value(peer)));
        ASSERT_TRUE(addrs) << text;
        ASSERT_EQ(addrs->peer.getAddr(), ipv4Text(peer)) << text;
    }
}

/**
 * Each well-formed IPv6 address from ProxyProtocolHeaderParser.WellFormedIpv6Addresses is parsed
 * back to the same address from a TLV.
 */
TEST(ParseSocketAddrsTlvTest, WellFormedIpv6Addresses) {
    for (const auto& text : proxy_protocol_test_util::kWellFormedIpv6Addresses) {
        std::array<uint8_t, 16> peer{};
        addrFromText(AF_INET6, text, peer.data());
        const auto addrs =
            parseSocketAddrsTlv(resultsWithSocketAddrs(ipv6Value({0, 0, 0, 0, 0, 0, 0, 0}, peer)));
        ASSERT_TRUE(addrs) << text;
        ASSERT_EQ(addrs->peer.getAddr(), ipv6Text(peer)) << text;
    }
}

/**
 * A TLV that does not match its address family fails with FailedToParse, instead of producing
 * addresses from the wrong bytes: an empty value, a length that is not the one for the
 * family (too short or with trailing bytes), and a family that is neither TCP over IPv4 nor TCP
 * over IPv6.
 */
TEST(ParseSocketAddrsTlvTest, RejectsMalformedValues) {
    const auto withFamily = [](std::string value, uint8_t family) {
        value[0] = static_cast<char>(family);
        return value;
    };
    const auto truncated = [](std::string value) {
        value.pop_back();
        return value;
    };
    const auto extended = [](std::string value) {
        value.push_back('\0');
        return value;
    };

    const std::vector<std::pair<std::string, std::string>> cases = {
        {"empty", std::string{}},
        {"family byte only", bytes({proxy_protocol_details::kTcpOverIpv4})},
        {"IPv4 too short", truncated(ipv4Value())},
        {"IPv4 with trailing bytes", extended(ipv4Value())},
        {"IPv6 too short", truncated(ipv6Value())},
        {"IPv6 with trailing bytes", extended(ipv6Value())},
        {"IPv6 without scope ids", ipv6Value({})},
        {"IPv6 with only the peer scope id", ipv6Value({0, 0, 0, 1})},
        {"IPv4 length with the IPv6 family",
         withFamily(ipv4Value(), proxy_protocol_details::kTcpOverIpv6)},
        {"IPv6 length with the IPv4 family",
         withFamily(ipv6Value(), proxy_protocol_details::kTcpOverIpv4)},
        {"unspecified family", withFamily(ipv4Value(), 0x00)},
        {"UDP over IPv4", withFamily(ipv4Value(), 0x12)},
        {"unix domain socket", withFamily(ipv4Value(), 0x31)},
        {"unknown family", withFamily(ipv4Value(), 0xFF)},
    };
    for (const auto& [name, value] : cases) {
        ASSERT_THROWS_CODE(parseSocketAddrsTlv(resultsWithSocketAddrs(value)),
                           DBException,
                           ErrorCodes::FailedToParse)
            << name;
    }
}

/**
 * A header with more than one socket addresses TLV is rejected, even when the TLVs are identical.
 */
TEST(ParseSocketAddrsTlvTest, RejectsDuplicateTlvs) {
    ParserResults results = resultsWithSocketAddrs(ipv4Value());
    results.tlvs.push_back({kProxyProtocolTypeSocketAddrs, ipv4Value()});
    ASSERT_THROWS_CODE(parseSocketAddrsTlv(results), DBException, ErrorCodes::FailedToParse);
}

/**
 * Parses fixed bytes for the socket addresses TLV. The bytes are written out literally, so the test
 * does not depend on the helpers or constants above.
 */
TEST(ParseSocketAddrsTlvTest, ParsesFixedIpv4Bytes) {
    std::string value = bytes({0x11});  // TCP over IPv4
    // peer 172.16.0.7
    value += bytes({172, 16, 0, 7});
    // listener 10.1.2.3
    value += bytes({10, 1, 2, 3});
    value += bytes({0x9C, 0x40});  // peer port 40000
    value += bytes({0x69, 0x8A});  // listener port 27018
    const auto addrs = parseSocketAddrsTlv(resultsWithSocketAddrs(value));
    ASSERT_TRUE(addrs);
    ASSERT_EQ(addrs->peer.getAddr(), "172.16.0.7");
    ASSERT_EQ(addrs->peer.getPort(), 40000u);
    ASSERT_EQ(addrs->listener.getAddr(), "10.1.2.3");
    ASSERT_EQ(addrs->listener.getPort(), 27018u);
}

/**
 * The IPv6 counterpart of ParsesFixedIpv4Bytes, with the big-endian scope ids that
 * follow the ports.
 */
TEST(ParseSocketAddrsTlvTest, ParsesFixedIpv6Bytes) {
    std::string value = bytes({0x21});  // TCP over IPv6
    // peer 2001:db8::7
    value += bytes({0x20, 0x01, 0x0D, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x07});
    // listener fd00::3
    value += bytes({0xFD, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x03});
    value += bytes({0x9C, 0x40});  // peer port 40000
    value += bytes({0x69, 0x8A});  // listener port 27018
    value += bytes({0, 0, 0, 0});  // peer scope id
    value += bytes({0, 0, 0, 0});  // listener scope id
    const auto addrs = parseSocketAddrsTlv(resultsWithSocketAddrs(value));
    ASSERT_TRUE(addrs);
    ASSERT_EQ(addrs->peer.getAddr(), "2001:db8::7");
    ASSERT_EQ(addrs->peer.getPort(), 40000u);
    ASSERT_EQ(addrs->listener.getAddr(), "fd00::3");
    ASSERT_EQ(addrs->listener.getPort(), 27018u);
}

}  // namespace
}  // namespace mongo::transport
