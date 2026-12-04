// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/util/string_map.h"

#include <cstddef>

namespace mongo::stage_builder {

struct SbBlueprintRewriteRuleStats {
    // Calls to apply(), including calls that did not change the plan.
    size_t attempts{0};

    // Calls to apply() that returned a replacement.
    size_t firings{0};
};

struct SbBlueprintRewriteStats {
    StringMap<SbBlueprintRewriteRuleStats> rules;
    bool converged{true};
};

}  // namespace mongo::stage_builder
