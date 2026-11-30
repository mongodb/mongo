// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0
#pragma once

#include "mongo/util/modules.h"

#include <string_view>

namespace mongo::otel::traces {

/** Wrapper class around a string to ensure `SpanName`s are only constructed in certain places. */
class [[MONGO_MOD_PUBLIC]] SpanName {
private:
    class Passkey {
        friend class SpanName;
        explicit constexpr Passkey() = default;
    };

public:
    /** DINO team must own all uses of this passkey variable. */
    [[MONGO_MOD_PRIVATE]] static constexpr Passkey passkeyForNetworkingAndObservabilityOnly{};

    /**
     * Note that this requires a passkey for construction, which only DINO code is allowed to use.
     */
    constexpr SpanName(Passkey, std::string_view name) : _name(name) {}

    constexpr std::string_view getName() const {
        return _name;
    }

    constexpr bool operator==(const SpanName& other) const {
        return getName() == other.getName();
    }

private:
    std::string_view _name;
};

/**
 * Registers a span name for a `mongo::Command`.
 */
[[MONGO_MOD_PUBLIC]] const SpanName& registerCommandSpanName(std::string_view name);

/**
 * Returns a SpanName for `name`, registering if not present, which will be valid for the lifetime
 * of the process.
 */
[[MONGO_MOD_PUBLIC]] const SpanName& getOrRegisterCommandSpanName(std::string_view name);

}  // namespace mongo::otel::traces
