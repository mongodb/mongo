// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0
#pragma once

#include "mongo/transport/proxy_protocol_header_parser.h"
#include "mongo/transport/session.h"
#include "mongo/transport/transport_options.h"
#include "mongo/util/net/sockaddr.h"

#include <memory>

#include <boost/optional.hpp>

namespace mongo::transport {

/**
 * Extracts SSLPeerInfo fields (SNI, DN, roles) from proxy protocol TLV data
 * and attaches them to the given session.
 *
 * - SNI is extracted from top-level TLVs (kProxyProtocolTypeAuthority).
 * - DN and roles are extracted from SSL sub-TLVs (kProxyProtocolSSLTlvDN,
 *   kProxyProtocolSSLTlvPeerRoles) under MONGO_CONFIG_SSL.
 * - SSLPeerInfo is set on the session only when at least one field is present.
 * - isTLS is always false (proxy protocol arrives over UDS, not TLS).
 * - tasserts if SSLPeerInfo already exists on the session.
 */
void applyProxyProtocolSSLPeerInfo(const ParserResults& results,
                                   const std::shared_ptr<Session>& session);

/**
 * The socket addresses carried by the kProxyProtocolTypeSocketAddrs TLV. See
 * kProxyProtocolTypeSocketAddrs for more details.
 */
struct SocketAddrs {
    // The directly connected peer.
    SockAddr peer;
    // The address that the connection was accepted on.
    SockAddr listener;
};

/**
 * Returns the addresses in the kProxyProtocolTypeSocketAddrs TLV of `results`, according to the
 * given proxyUnixSocketSocketAddrsTlvMode. It is only used for connections over the unix domain
 * socket. A LOCAL header returns boost::none, since the proxy itself made the connection and it
 * has no client addresses.
 *
 * - If the mode is "ignore", returns boost::none without checking for the TLV.
 * - If the mode is "prefer", returns the addresses when the TLV is present, and boost::none when it
 *   is absent.
 * - If the mode is "require", returns the addresses when the TLV is present, and throws
 *   ProtocolError when the TLV is absent from a client connection.
 *
 * In "prefer" and "require" mode:
 * - For LOCAL headers, throws ProtocolError if the TLV is present.
 * - For non-LOCAL headers, throws ProtocolError if the TLV is present but there are no endpoints.
 *   The parser also leaves endpoints unset when the header has an unspecified address family.
 *   However, such headers are not expected on the unix domain socket.
 * - Throws FailedToParse if the TLV is duplicated or malformed (see kProxyProtocolTypeSocketAddrs
 *   for the value layout).
 */
boost::optional<SocketAddrs> parseSocketAddrsTlv(SocketAddrsTlvMode mode,
                                                 const ParserResults& results);

}  // namespace mongo::transport
