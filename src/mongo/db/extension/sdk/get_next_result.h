// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0
#pragma once

#include "mongo/bson/bsonobj.h"
#include "mongo/db/extension/sdk/negotiated_capability.h"
#include "mongo/db/extension/shared/get_next_result.h"
#include "mongo/util/modules.h"

namespace mongo::extension::sdk {

/**
 * Extension-side factory for an ExtensionBSONObj backed by a freshly allocated ByteBuf, supplying
 * the negotiated capability version implicitly.
 *
 * The host may hold several extensions open at several different negotiated versions, so there the
 * capability genuinely varies and ExtensionBSONObj::makeAsByteBuf() must be given one explicitly.
 * An extension library is the opposite: it negotiates exactly one version for its entire lifetime.
 * This overload makes that the default and mirrors the status-conversion overloads in
 * sdk/extension_status.h.
 */
inline ExtensionBSONObj makeExtensionBSONObjAsByteBuf(const BSONObj& bsonObj) {
    return ExtensionBSONObj::makeAsByteBuf(bsonObj, negotiatedCapabilityVersion());
}

}  // namespace mongo::extension::sdk
