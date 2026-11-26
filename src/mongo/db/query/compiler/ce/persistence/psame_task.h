// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/util/modules.h"

namespace mongo {

/**
 * Base for PSAME task data. Concrete tasks describe the requested statistics operation; execution
 * belongs to a separate PSAMETaskExecutor. Tasks own any data needed after the publisher returns.
 */
class [[MONGO_MOD_PUBLIC]] PSAMETask {
public:
    virtual ~PSAMETask() = default;
};

}  // namespace mongo
