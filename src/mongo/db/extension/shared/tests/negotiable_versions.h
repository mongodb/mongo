// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0
#pragma once

#include "mongo/db/extension/shared/extension_version.h"
#include "mongo/db/extension/shared/per_version_adapter.h"
#include "mongo/unittest/unittest.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <utility>

namespace mongo::extension {

/**
 * The packed value of every negotiable (major, minor), oldest to newest.
 *
 * Deliberately enumerated here, from kSupportedVersionMaxima, instead of reusing whatever
 * getNegotiatedVersionInstance walks: a test that shares the code under test's enumeration cannot
 * notice that enumeration missing a version.
 */
constexpr auto negotiablePackedVersions() {
    std::array<uint32_t, totalNegotiableVersions(kSupportedVersionMaxima)> packed{};
    size_t i = 0;
    for (const auto& rowMax : kSupportedVersionMaxima) {
        for (uint32_t minor = 0; minor <= rowMax.minorVersion(); ++minor) {
            packed[i++] = static_cast<uint32_t>(CapabilityVersion(rowMax.majorVersion(), minor));
        }
    }
    return packed;
}
inline constexpr auto kNegotiablePackedVersions = negotiablePackedVersions();

static_assert(kNegotiablePackedVersions.size() == totalNegotiableVersions(kSupportedVersionMaxima));
static_assert(
    kNegotiablePackedVersions.front() ==
    static_cast<uint32_t>(CapabilityVersion(kSupportedVersionMaxima.front().majorVersion(), 0)));
static_assert(kNegotiablePackedVersions.back() ==
              static_cast<uint32_t>(kSupportedVersionMaxima.back()));

template <typename Seq>
struct NegotiableVersionTypes;
template <size_t... I>
struct NegotiableVersionTypes<std::index_sequence<I...>> {
    using type = testing::Types<std::integral_constant<uint32_t, kNegotiablePackedVersions[I]>...>;
};

/**
 * One std::integral_constant<uint32_t, packed> type per negotiable version, for use with
 * TYPED_TEST_SUITE, so a minor bump adds its version to every typed test.
 */
using NegotiableVersions =
    NegotiableVersionTypes<std::make_index_sequence<kNegotiablePackedVersions.size()>>::type;

}  // namespace mongo::extension
