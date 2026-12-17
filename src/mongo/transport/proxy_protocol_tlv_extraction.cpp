// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0
#include "mongo/transport/proxy_protocol_tlv_extraction.h"

#include "mongo/config.h"
#include "mongo/logv2/log.h"
#include "mongo/platform/endian.h"
#include "mongo/transport/transport_options.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/net/ssl_peer_info.h"

#ifdef MONGO_CONFIG_SSL
#include "mongo/util/net/ssl_manager.h"
#endif

#include <algorithm>
#include <cstdint>
#include <string_view>

#include <boost/optional.hpp>
#include <fmt/format.h>

#ifndef _WIN32
#include <netinet/in.h>
#endif

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kNetwork

namespace mongo::transport {

void applyProxyProtocolSSLPeerInfo(const ParserResults& results,
                                   const std::shared_ptr<Session>& session) {
    // Extract SNI from top-level TLVs.
    boost::optional<std::string> sni;
    for (const auto& tlv : results.tlvs) {
        if (tlv.type == kProxyProtocolTypeAuthority) {
            sni = tlv.data;
            LOGV2_DEBUG(11973600, 4, "Parsed SNI from proxy protocol header", "sni"_attr = sni);
            break;
        }
    }

#ifdef MONGO_CONFIG_SSL
    {
        SSLX509Name dn;
        stdx::unordered_set<RoleName> parsedRoles;

        // Extract the DN and roles from the proxy protocol SSL sub-TLVs.
        if (results.sslTlvs) {
            for (const auto& subTLV : results.sslTlvs->subTLVs) {
                if (subTLV.type == kProxyProtocolSSLTlvDN) {
                    auto swDN = parseDN(subTLV.data);
                    uassertStatusOK(swDN);
                    dn = std::move(swDN.getValue());
                } else if (subTLV.type == kProxyProtocolSSLTlvPeerRoles) {
                    ConstDataRange rolesCDR(subTLV.data);
                    auto swRoles = parsePeerRoles(rolesCDR);
                    uassertStatusOK(swRoles);
                    parsedRoles = std::move(swRoles.getValue());
                }
            }
        }

        // Set the SSLPeerInfo fields based on the parsed TLV data.
        if (sni || !dn.empty() || !parsedRoles.empty()) {
            uassert(ErrorCodes::BadValue,
                    "Proxy protocol header contains roles without a subject DN",
                    parsedRoles.empty() || !dn.empty());
            auto& sslPeerInfo = SSLPeerInfo::forSession(session);
            uassert(11793600,
                    "SSLPeerInfo is not empty during proxy protocol header parsing",
                    !sslPeerInfo);
            // Always set the isTLS flag to false here because the actual ingress connection
            // from the proxy protocol header is not a TLS connection, even if the original client
            // used TLS to connect to the proxy
            sslPeerInfo = std::make_shared<SSLPeerInfo>(
                false, std::move(dn), std::move(sni), std::move(parsedRoles));
        }
    }
#endif
}

boost::optional<SocketAddrs> parseSocketAddrsTlv(SocketAddrsTlvMode mode,
                                                 const ParserResults& results) {
    if (mode == SocketAddrsTlvMode::kIgnore) {
        return boost::none;
    }

    const ProxiedSupplementaryDataEntry* entry = nullptr;
    for (const auto& tlv : results.tlvs) {
        if (tlv.type != kProxyProtocolTypeSocketAddrs) {
            continue;
        }
        uassert(ErrorCodes::FailedToParse,
                "Proxy Protocol Version 2 header has more than one socket addresses TLV",
                !entry);
        entry = &tlv;
    }

    // A LOCAL header has no client connection, so it never has a socket addresses TLV.
    if (results.isLocal) {
        uassert(ErrorCodes::ProtocolError,
                "A LOCAL proxy protocol header must not contain the socket addresses TLV",
                !entry);
        return boost::none;
    }

    if (!entry) {
        uassert(ErrorCodes::ProtocolError,
                "The PROXY header of a client connection must contain the socket addresses TLV in "
                "require mode",
                mode != SocketAddrsTlvMode::kRequire);
        return boost::none;
    }

    // The socket addresses TLV is present, so the header must have endpoints, since the TLV
    // describes a client connection. The header parser also leaves the endpoints empty when the
    // header has an unspecified address family. However, such headers are not expected on the unix
    // domain socket.
    uassert(ErrorCodes::ProtocolError,
            "The PROXY header of a client connection must contain addresses",
            results.endpoints);

    std::string_view value = entry->data;
    uassert(ErrorCodes::FailedToParse,
            "Proxy Protocol Version 2 socket addresses TLV is empty",
            !value.empty());
    const auto family = proxy_protocol_details::extract<uint8_t>(value);

    const auto checkSize = [&](size_t expected) {
        uassert(ErrorCodes::FailedToParse,
                fmt::format("Proxy Protocol Version 2 socket addresses TLV has the wrong length "
                            "for its address family. Expected {} but got {}",
                            expected,
                            value.size()),
                value.size() == expected);
    };

    switch (family) {
        case proxy_protocol_details::kTcpOverIpv4: {
            checkSize(proxy_protocol_details::kIPv4AddressBlockSize);
            sockaddr_in peer{};
            sockaddr_in listener{};
            proxy_protocol_details::parseIpAddressBlock(value, peer, listener);
            return SocketAddrs{SockAddr(reinterpret_cast<sockaddr*>(&peer), sizeof(peer)),
                               SockAddr(reinterpret_cast<sockaddr*>(&listener), sizeof(listener))};
        }
        case proxy_protocol_details::kTcpOverIpv6: {
            // The value is the address block followed by the peer and listener scope ids, each a
            // uint32_t.
            checkSize(proxy_protocol_details::kIPv6AddressBlockSize + 2 * sizeof(uint32_t));
            sockaddr_in6 peer{};
            sockaddr_in6 listener{};
            proxy_protocol_details::parseIpAddressBlock(value, peer, listener);
            // The scope ids are big-endian. sockaddr_in6 stores them in host order, so they are
            // converted.
            peer.sin6_scope_id =
                endian::bigToNative(proxy_protocol_details::extract<uint32_t>(value));
            listener.sin6_scope_id =
                endian::bigToNative(proxy_protocol_details::extract<uint32_t>(value));
            return SocketAddrs{SockAddr(reinterpret_cast<sockaddr*>(&peer), sizeof(peer)),
                               SockAddr(reinterpret_cast<sockaddr*>(&listener), sizeof(listener))};
        }
    }
    uasserted(ErrorCodes::FailedToParse,
              fmt::format("Proxy Protocol Version 2 socket addresses TLV has an unsupported "
                          "address family: 0x{:02x}",
                          family));
}

}  // namespace mongo::transport
