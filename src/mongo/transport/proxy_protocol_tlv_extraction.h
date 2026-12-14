// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0
#pragma once

#include "mongo/transport/proxy_protocol_header_parser.h"
#include "mongo/transport/session.h"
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
 * Extracts the addresses carried by the kProxyProtocolTypeSocketAddrs TLV of `results`.
 *
 * - Returns boost::none if the header has no such TLV.
 * - Throws FailedToParse if the TLV is duplicated or malformed (see
 *   kProxyProtocolTypeSocketAddrs for the value layout).
 *
 * This is separate from parseProxyProtocolHeader on purpose: the TLV is only sent by the
 * pre-auth process over the unix domain socket.
 */
boost::optional<SocketAddrs> parseSocketAddrsTlv(const ParserResults& results);

}  // namespace mongo::transport
