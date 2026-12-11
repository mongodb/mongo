// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0
#pragma once

#include "mongo/db/extension/sdk/negotiated_capability.h"
#include "mongo/db/extension/shared/handle/handle.h"
#include "mongo/util/modules.h"

namespace mongo::extension::sdk {

/**
 * Constructs 'HandleT' around 'ptr' at the version this extension library negotiated with the
 * host.
 *
 * Handles require their capability to be named explicitly, because the host holds one per loaded
 * extension and nothing else can supply the right one. An extension library is the other case: it
 * negotiates exactly once for its whole lifetime (see negotiated_capability.h), so the negotiated
 * version is not a guess here, it is the only answer. This is the same reasoning behind the sdk::
 * overloads in extension_status.h, which take their capability from the same place.
 *
 * Only call this from extension code. Host code must thread the version down from the handle or
 * adapter it already holds.
 */
template <typename HandleT, typename T>
HandleT makeNegotiatedHandle(T* ptr) {
    return HandleT(ptr, negotiatedCapabilityVersion());
}

}  // namespace mongo::extension::sdk
