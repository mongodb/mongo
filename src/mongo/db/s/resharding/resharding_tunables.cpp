// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/s/resharding/resharding_tunables.h"

#include "mongo/db/s/resharding/for_each_resharding_tunable.inl"
#include "mongo/db/s/resharding/resharding_runtime_server_parameters_gen.h"

// Sets the tunable `Name` to the current value of the server parameter `param`, unless it was
// explicitly specified. Operates on the `tunables` argument of the enclosing function.
#define FILL_IF_UNSET(Name, param)        \
    if (!tunables.get##Name()) {          \
        tunables.set##Name(param.load()); \
    }

namespace mongo {
namespace resharding {

void fillDefaults(ReshardingTunables& tunables) {
    FOR_EACH_RESHARDING_TUNABLE(FILL_IF_UNSET)
}

#undef FILL_IF_UNSET

}  // namespace resharding

ReshardingTunablesWithFallback::ReshardingTunablesWithFallback(
    boost::optional<ReshardingTunables> tunables)
    : _tunables(tunables.value_or(ReshardingTunables{})) {}

#define DEFINE_TUNABLE_GETTER(Name, param)                    \
    ReshardingTunableValue<&ReshardingTunables::get##Name>    \
        ReshardingTunablesWithFallback::get##Name() const {   \
        const auto tunable = _tunables.get##Name();           \
        return tunable ? *tunable : resharding::param.load(); \
    }

FOR_EACH_RESHARDING_TUNABLE(DEFINE_TUNABLE_GETTER)
#undef DEFINE_TUNABLE_GETTER
#undef FOR_EACH_RESHARDING_TUNABLE

}  // namespace mongo
