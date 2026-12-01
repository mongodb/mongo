// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/query/random_utils.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/modules.h"

#include <bitset>
#include <cstddef>
#include <string>

namespace mongo::join_ordering {

/**
 * The types of joins we support in JoinPlans.
 */
enum class JoinMethod {
    // Nested loop join.
    NLJ,
    // Hash join.
    HJ,
    // Index-nested loop join.
    INLJ,
};

constexpr std::size_t kNumJoinMethods = 3;
constexpr unsigned long long kAllJoinMethodsMask = (1ULL << kNumJoinMethods) - 1;

/**
 * Tracks which join methods are enabled. All methods are enabled by default.
 */
class EnabledJoinMethods {
public:
    EnabledJoinMethods() = default;

    static EnabledJoinMethods only(JoinMethod method) {
        EnabledJoinMethods methods;
        methods._bits.reset();
        methods._bits.set(indexOf(method));
        return methods;
    }

    inline bool enabled(JoinMethod method) const {
        return _bits[indexOf(method)];
    }

    inline bool all() const {
        return _bits.all();
    }

    inline bool any() const {
        return _bits.any();
    }

    inline size_t numEnabled() const {
        return _bits.count();
    }

    JoinMethod pickRandom(random_utils::PseudoRandomGenerator& rand) const;

    inline EnabledJoinMethods& unset(JoinMethod method) {
        _bits[indexOf(method)] = false;
        return *this;
    }

    bool operator==(const EnabledJoinMethods& other) const = default;

private:
    inline static std::size_t indexOf(JoinMethod method) {
        auto index = static_cast<std::size_t>(method);
        tassert(13827602, "Invalid join method", index < kNumJoinMethods);
        return index;
    }

    std::bitset<kNumJoinMethods> _bits{kAllJoinMethodsMask};
};

/**
 * Helpers to serialize/deserialize join method. Deserialization uasserts if string is not a valid
 * join method.
 */
std::string joinMethodToString(JoinMethod method);
JoinMethod joinMethodFromString(const std::string& method);

}  // namespace mongo::join_ordering
