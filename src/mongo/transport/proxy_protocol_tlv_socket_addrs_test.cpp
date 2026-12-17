// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/transport/proxy_protocol_header_parser.h"
#include "mongo/transport/proxy_protocol_test_util.h"
#include "mongo/transport/proxy_protocol_tlv_extraction.h"
#include "mongo/transport/transport_options.h"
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

#include <boost/optional/optional.hpp>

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

/** The kinds of header that the parser can return, as the mode matrix sees them. */
enum class HeaderKind {
    // A LOCAL header, which has no address block.
    kLocal,
    // A non-LOCAL header with an IPv4 address block.
    kProxyIpv4,
    // A non-LOCAL header with an unspecified address family.
    kProxyUnspec,
};

/**
 * Returns parser results for a header of the given kind. If socketAddrsValue is set, the results
 * also have a socket addresses TLV with that value.
 */
ParserResults makeParserResults(boost::optional<std::string> socketAddrsValue,
                                HeaderKind headerKind = HeaderKind::kProxyIpv4) {
    ParserResults results;
    results.isLocal = headerKind == HeaderKind::kLocal;
    if (headerKind == HeaderKind::kProxyIpv4) {
        results.endpoints = ProxiedEndpoints{};
    }
    if (socketAddrsValue) {
        results.tlvs.push_back({kProxyProtocolTypeSocketAddrs, std::move(*socketAddrsValue)});
    }
    return results;
}

/** The modes that the parser helper accepts. */
constexpr std::array kAllModes = {
    SocketAddrsTlvMode::kIgnore,
    SocketAddrsTlvMode::kPrefer,
    SocketAddrsTlvMode::kRequire,
};


/**
 * Each test in this fixture runs in every mode of the parser helper. In "ignore" mode, the server
 * never parses the TLV. In "prefer" mode, it parses the TLV when it is present. In "require" mode,
 * it rejects a client connection without the TLV.
 */
class ParseSocketAddrsTlvWithModeTest : public ::testing::TestWithParam<SocketAddrsTlvMode> {};

/**
 * Without the socket addresses TLV, there is nothing to parse, even when other TLVs are present.
 */
TEST_P(ParseSocketAddrsTlvWithModeTest, ReturnsNoneWithoutTheTlv) {
    ParserResults results;
    results.endpoints = ProxiedEndpoints{};
    results.tlvs.push_back({kProxyProtocolTypeAuthority, "my.mongodb.com"});
    results.tlvs.push_back({0x04, std::string(1, '\0')});  // PP2_TYPE_NOOP
    if (GetParam() == SocketAddrsTlvMode::kRequire) {
        ASSERT_THROWS_CODE(
            parseSocketAddrsTlv(GetParam(), results), DBException, ErrorCodes::ProtocolError);
        return;
    }
    ASSERT_FALSE(parseSocketAddrsTlv(GetParam(), results));
}

/** An IPv4 TLV yields the peer and the listener, with their addresses and ports. */
TEST_P(ParseSocketAddrsTlvWithModeTest, ParsesIpv4) {
    const auto addrs = parseSocketAddrsTlv(GetParam(), makeParserResults(ipv4Value()));
    if (GetParam() == SocketAddrsTlvMode::kIgnore) {
        ASSERT_FALSE(addrs);
        return;
    }
    ASSERT_TRUE(addrs);

    ASSERT_EQ(addrs->peer.getType(), AF_INET);
    ASSERT_EQ(addrs->peer.getAddr(), ipv4Text(kPeerIpv4));
    ASSERT_EQ(addrs->peer.getPort(), kPeerPort);

    ASSERT_EQ(addrs->listener.getType(), AF_INET);
    ASSERT_EQ(addrs->listener.getAddr(), ipv4Text(kListenerIpv4));
    ASSERT_EQ(addrs->listener.getPort(), kListenerPort);
}

/** An IPv6 TLV yields the peer and the listener, with their addresses and ports. */
TEST_P(ParseSocketAddrsTlvWithModeTest, ParsesIpv6) {
    const auto addrs = parseSocketAddrsTlv(GetParam(), makeParserResults(ipv6Value()));
    if (GetParam() == SocketAddrsTlvMode::kIgnore) {
        ASSERT_FALSE(addrs);
        return;
    }
    ASSERT_TRUE(addrs);

    ASSERT_EQ(addrs->peer.getType(), AF_INET6);
    ASSERT_EQ(addrs->peer.getAddr(), ipv6Text(kPeerIpv6));
    ASSERT_EQ(addrs->peer.getPort(), kPeerPort);

    ASSERT_EQ(addrs->listener.getType(), AF_INET6);
    ASSERT_EQ(addrs->listener.getAddr(), ipv6Text(kListenerIpv6));
    ASSERT_EQ(addrs->listener.getPort(), kListenerPort);
}

/**
 * The scope ids of an IPv6 TLV, peer first and big-endian, are applied to the addresses.
 */
TEST_P(ParseSocketAddrsTlvWithModeTest, ParsesIpv6ScopeIds) {
    const auto addrs =
        parseSocketAddrsTlv(GetParam(), makeParserResults(ipv6Value({0, 0, 0, 2, 0, 0, 0, 3})));
    if (GetParam() == SocketAddrsTlvMode::kIgnore) {
        ASSERT_FALSE(addrs);
        return;
    }
    ASSERT_TRUE(addrs);

    const auto scopeId = [](const SockAddr& addr) {
        return reinterpret_cast<const sockaddr_in6*>(addr.raw())->sin6_scope_id;
    };
    ASSERT_EQ(scopeId(addrs->peer), 2u);
    ASSERT_EQ(scopeId(addrs->listener), 3u);
}

/**
 * The TLV is found among other top-level TLVs, wherever it is, and the SSL TLVs, which are kept
 * separately, do not matter.
 */
TEST_P(ParseSocketAddrsTlvWithModeTest, FindsTheTlvAmongOthers) {
    ParserResults results;
    results.endpoints = ProxiedEndpoints{};
    results.tlvs.push_back({kProxyProtocolTypeAuthority, "my.mongodb.com"});
    results.tlvs.push_back({kProxyProtocolTypeSocketAddrs, ipv4Value()});
    results.tlvs.push_back({0x04, std::string(1, '\0')});  // PP2_TYPE_NOOP
    results.sslTlvs = ProxiedSSLData{};

    const auto addrs = parseSocketAddrsTlv(GetParam(), results);
    if (GetParam() == SocketAddrsTlvMode::kIgnore) {
        ASSERT_FALSE(addrs);
        return;
    }
    ASSERT_TRUE(addrs);
    ASSERT_EQ(addrs->peer.getAddr(), ipv4Text(kPeerIpv4));
    ASSERT_EQ(addrs->listener.getAddr(), ipv4Text(kListenerIpv4));
}

/**
 * Each well-formed IPv4 address from ProxyProtocolHeaderParser.WellFormedIpv4Addresses is parsed
 * back to the same address from a TLV.
 */
TEST_P(ParseSocketAddrsTlvWithModeTest, WellFormedIpv4Addresses) {
    for (const auto& text : proxy_protocol_test_util::kWellFormedIpv4Addresses) {
        std::array<uint8_t, 4> peer{};
        addrFromText(AF_INET, text, peer.data());
        const auto addrs = parseSocketAddrsTlv(GetParam(), makeParserResults(ipv4Value(peer)));
        if (GetParam() == SocketAddrsTlvMode::kIgnore) {
            ASSERT_FALSE(addrs) << text;
            continue;
        }
        ASSERT_TRUE(addrs) << text;
        ASSERT_EQ(addrs->peer.getAddr(), ipv4Text(peer)) << text;
    }
}

/**
 * Each well-formed IPv6 address from ProxyProtocolHeaderParser.WellFormedIpv6Addresses is parsed
 * back to the same address from a TLV.
 */
TEST_P(ParseSocketAddrsTlvWithModeTest, WellFormedIpv6Addresses) {
    for (const auto& text : proxy_protocol_test_util::kWellFormedIpv6Addresses) {
        std::array<uint8_t, 16> peer{};
        addrFromText(AF_INET6, text, peer.data());
        const auto addrs = parseSocketAddrsTlv(
            GetParam(), makeParserResults(ipv6Value({0, 0, 0, 0, 0, 0, 0, 0}, peer)));
        if (GetParam() == SocketAddrsTlvMode::kIgnore) {
            ASSERT_FALSE(addrs) << text;
            continue;
        }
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
TEST_P(ParseSocketAddrsTlvWithModeTest, RejectsMalformedValues) {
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
        const auto results = makeParserResults(value);
        if (GetParam() == SocketAddrsTlvMode::kIgnore) {
            ASSERT_FALSE(parseSocketAddrsTlv(GetParam(), results)) << name;
            continue;
        }
        ASSERT_THROWS_CODE(
            parseSocketAddrsTlv(GetParam(), results), DBException, ErrorCodes::FailedToParse)
            << name;
    }
}

/**
 * A header with more than one socket addresses TLV is rejected, even when the TLVs are identical.
 */
TEST_P(ParseSocketAddrsTlvWithModeTest, RejectsDuplicateTlvs) {
    ParserResults results = makeParserResults(ipv4Value());
    results.tlvs.push_back({kProxyProtocolTypeSocketAddrs, ipv4Value()});
    if (GetParam() == SocketAddrsTlvMode::kIgnore) {
        ASSERT_FALSE(parseSocketAddrsTlv(GetParam(), results));
        return;
    }
    ASSERT_THROWS_CODE(
        parseSocketAddrsTlv(GetParam(), results), DBException, ErrorCodes::FailedToParse);
}

/**
 * Parses fixed bytes for the socket addresses TLV. The bytes are written out literally, so the test
 * does not depend on the helpers or constants above.
 */
TEST_P(ParseSocketAddrsTlvWithModeTest, ParsesFixedIpv4Bytes) {
    std::string value = bytes({0x11});  // TCP over IPv4
    // peer 172.16.0.7
    value += bytes({172, 16, 0, 7});
    // listener 10.1.2.3
    value += bytes({10, 1, 2, 3});
    value += bytes({0x9C, 0x40});  // peer port 40000
    value += bytes({0x69, 0x8A});  // listener port 27018
    const auto addrs = parseSocketAddrsTlv(GetParam(), makeParserResults(value));
    if (GetParam() == SocketAddrsTlvMode::kIgnore) {
        ASSERT_FALSE(addrs);
        return;
    }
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
TEST_P(ParseSocketAddrsTlvWithModeTest, ParsesFixedIpv6Bytes) {
    std::string value = bytes({0x21});  // TCP over IPv6
    // peer 2001:db8::7
    value += bytes({0x20, 0x01, 0x0D, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x07});
    // listener fd00::3
    value += bytes({0xFD, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x03});
    value += bytes({0x9C, 0x40});  // peer port 40000
    value += bytes({0x69, 0x8A});  // listener port 27018
    value += bytes({0, 0, 0, 0});  // peer scope id
    value += bytes({0, 0, 0, 0});  // listener scope id
    const auto addrs = parseSocketAddrsTlv(GetParam(), makeParserResults(value));
    if (GetParam() == SocketAddrsTlvMode::kIgnore) {
        ASSERT_FALSE(addrs);
        return;
    }
    ASSERT_TRUE(addrs);
    ASSERT_EQ(addrs->peer.getAddr(), "2001:db8::7");
    ASSERT_EQ(addrs->peer.getPort(), 40000u);
    ASSERT_EQ(addrs->listener.getAddr(), "fd00::3");
    ASSERT_EQ(addrs->listener.getPort(), 27018u);
}

INSTANTIATE_TEST_SUITE_P(Modes,
                         ParseSocketAddrsTlvWithModeTest,
                         ::testing::ValuesIn(kAllModes),
                         [](const ::testing::TestParamInfo<SocketAddrsTlvMode>& info) {
                             return std::string(toString(info.param));
                         });

/** The outcome that parsing is expected to have for one case of the mode matrix. */
enum class Expectation {
    // Returns the addresses.
    kAddrs,
    // Returns none.
    kNone,
    // Throws ProtocolError.
    kProtocolError,
    // Throws FailedToParse.
    kFailedToParse,
};

/** Whether the header contains the socket addresses TLV. */
enum class SocketAddrsTlvPresence {
    kAbsent,
    kPresent,
};

/**
 * One case of the mode matrix: the proxyUnixSocketSocketAddrsTlvMode, the header kind, whether
 * it contains the socket addresses TLV, and the expected outcome.
 */
struct SocketAddrsTlvModeParam {
    SocketAddrsTlvMode mode;
    HeaderKind headerKind;
    SocketAddrsTlvPresence socketAddrsTlv;
    Expectation expectation;
};

using enum SocketAddrsTlvMode;
using enum HeaderKind;
using enum SocketAddrsTlvPresence;
using enum Expectation;

class ParseSocketAddrsTlvModeTest : public ::testing::TestWithParam<SocketAddrsTlvModeParam> {};

/**
 * In "ignore" mode, the TLV is never parsed. In "prefer" mode, the addresses are returned when the
 * TLV is present. In "require" mode, a client connection without the TLV is rejected. A LOCAL
 * header returns none, and in "prefer" and "require" mode it is rejected with ProtocolError when it
 * contains the TLV.
 */
TEST_P(ParseSocketAddrsTlvModeTest, ParsesOrRejects) {
    const auto& param = GetParam();
    const auto results = makeParserResults(
        param.socketAddrsTlv == kPresent ? boost::optional<std::string>{ipv4Value()} : boost::none,
        param.headerKind);

    if (param.expectation == kProtocolError) {
        ASSERT_THROWS_CODE(
            parseSocketAddrsTlv(param.mode, results), DBException, ErrorCodes::ProtocolError);
        return;
    }
    if (param.expectation == kFailedToParse) {
        ASSERT_THROWS_CODE(
            parseSocketAddrsTlv(param.mode, results), DBException, ErrorCodes::FailedToParse);
        return;
    }

    const auto addrs = parseSocketAddrsTlv(param.mode, results);
    ASSERT_EQ(addrs.has_value(), param.expectation == kAddrs);
    if (addrs) {
        ASSERT_EQ(addrs->peer.getAddr(), ipv4Text(kPeerIpv4));
    }
}

INSTANTIATE_TEST_SUITE_P(
    Values,
    ParseSocketAddrsTlvModeTest,
    ::testing::Values(
        //                       mode      headerKind     socketAddrsTlv           expectation
        // "ignore" never reads the TLV, so every header returns none.
        SocketAddrsTlvModeParam{kIgnore, kProxyIpv4, kPresent, kNone},
        SocketAddrsTlvModeParam{kIgnore, kProxyIpv4, kAbsent, kNone},
        SocketAddrsTlvModeParam{kIgnore, kLocal, kPresent, kNone},
        SocketAddrsTlvModeParam{kIgnore, kLocal, kAbsent, kNone},
        SocketAddrsTlvModeParam{kIgnore, kProxyUnspec, kPresent, kNone},
        SocketAddrsTlvModeParam{kIgnore, kProxyUnspec, kAbsent, kNone},

        // "prefer" returns the addresses when the TLV is present, and none when it is absent.
        SocketAddrsTlvModeParam{kPrefer, kProxyIpv4, kPresent, kAddrs},
        SocketAddrsTlvModeParam{kPrefer, kProxyIpv4, kAbsent, kNone},
        SocketAddrsTlvModeParam{kPrefer, kLocal, kPresent, kProtocolError},
        SocketAddrsTlvModeParam{kPrefer, kLocal, kAbsent, kNone},
        SocketAddrsTlvModeParam{kPrefer, kProxyUnspec, kPresent, kProtocolError},
        SocketAddrsTlvModeParam{kPrefer, kProxyUnspec, kAbsent, kNone},

        // "require" also rejects a non-LOCAL header without the TLV.
        SocketAddrsTlvModeParam{kRequire, kProxyIpv4, kPresent, kAddrs},
        SocketAddrsTlvModeParam{kRequire, kProxyIpv4, kAbsent, kProtocolError},
        SocketAddrsTlvModeParam{kRequire, kLocal, kPresent, kProtocolError},
        SocketAddrsTlvModeParam{kRequire, kLocal, kAbsent, kNone},
        SocketAddrsTlvModeParam{kRequire, kProxyUnspec, kPresent, kProtocolError},
        SocketAddrsTlvModeParam{kRequire, kProxyUnspec, kAbsent, kProtocolError}),
    [](const ::testing::TestParamInfo<SocketAddrsTlvModeParam>& info) {
        const auto& param = info.param;
        const char* headerKindName = param.headerKind == HeaderKind::kLocal ? "Local"
            : param.headerKind == HeaderKind::kProxyIpv4                    ? "ProxyIpv4"
                                                                            : "ProxyUnspec";
        return std::string(toString(param.mode)) + headerKindName +
            (param.socketAddrsTlv == kPresent ? "WithSocketAddrsTlv" : "WithoutSocketAddrsTlv");
    });

}  // namespace
}  // namespace mongo::transport
