// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/util/modules.h"

namespace mongo {

/**
 * Base for PSAME task data.
 */
class [[MONGO_MOD_PUBLIC]] PSAMETask {
public:
    virtual ~PSAMETask() = default;
};

}  // namespace mongo
