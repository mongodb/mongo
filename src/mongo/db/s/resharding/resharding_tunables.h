// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/s/resharding/for_each_resharding_tunable.inl"
#include "mongo/s/resharding/resharding_tunables_gen.h"

#include <functional>
#include <type_traits>

#include <boost/optional.hpp>

namespace mongo {
namespace resharding {

/**
 * Sets every tunable that is still unset to the current value of the corresponding resharding
 * server parameter on this node. Tunables that were explicitly specified are left untouched.
 *
 * This is called once, by the resharding coordinator on the config server, when an operation
 * starts. The resulting complete set is persisted and sent to the participants, so that the
 * server parameters of the individual nodes no longer influence the operation.
 */
void fillDefaults(ReshardingTunables& tunables);

}  // namespace resharding

template <auto Getter>
using ReshardingTunableValue = typename std::remove_cvref_t<
    std::invoke_result_t<decltype(Getter), const ReshardingTunables&>>::value_type;

/**
 * The tunables of an operation, as received by a participant. Each getter returns the value the
 * coordinator resolved, or the current value of the corresponding server parameter on this node if
 * none was resolved, which is the case for operations started while
 * featureFlagConcurrentResharding is disabled.
 *
 * Participants must read tunables through this type instead of the server parameters directly.
 *
 * This class is primarily derived from for_each_resharding_tunable.inl, which is the single source
 * of truth for the mapping between server parameters and tunables. Any new resharding runtime
 * parameter must be added there.
 *
 * TODO (SERVER-136491): Once featureFlagConcurrentResharding is removed, we can start to expect
 * that none of the tunables are boost::none. Participants can then tassert that they are all set
 * and read them directly, without falling back to the server parameters.
 */
class ReshardingTunablesWithFallback {
public:
    ReshardingTunablesWithFallback() = default;
    explicit ReshardingTunablesWithFallback(boost::optional<ReshardingTunables> tunables);

#define DECLARE_TUNABLE_GETTER(Name, param) \
    ReshardingTunableValue<&ReshardingTunables::get##Name> get##Name() const;

    FOR_EACH_RESHARDING_TUNABLE(DECLARE_TUNABLE_GETTER)
#undef DECLARE_TUNABLE_GETTER
#undef FOR_EACH_RESHARDING_TUNABLE

private:
    ReshardingTunables _tunables;
};

}  // namespace mongo
