// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0
#pragma once

#include "mongo/db/extension/shared/extension_version.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/modules.h"

#include <concepts>
#include <cstdint>
#include <type_traits>
#include <utility>

#include <fmt/format.h>

/**
 * Declares the capability range [minCap, maxCap] an adapter implements. Every adapter must use one
 * of these macros, in a public section of its class body; CApiAdapter rejects an adapter that
 * declares 'kCapabilityBounds' any other way. They mirror the handle-side
 * MONGO_EXTENSION_DECLARE_*_CAPABILITY_BOUNDS macros in shared/handle/handle.h:
 *
 *   - MONGO_EXTENSION_ADAPTER_ACTIVE_BASELINE_CAPABILITY_BOUNDS(): in every released version.
 *   - MONGO_EXTENSION_ADAPTER_ACTIVE_CAPABILITY_BOUNDS(minCap): added in 'minCap'.
 *   - MONGO_EXTENSION_ADAPTER_CAPABILITY_BOUNDS(minCap, maxCap): retired after 'maxCap'.
 *
 * The value must match the C type's handle-side declaration; sdk/tests/adapter_bounds_test.cpp
 * checks that they agree.
 */
#define MONGO_EXTENSION_ADAPTER_CAPABILITY_BOUNDS(minCap, maxCap)                        \
    static_assert(::mongo::extension::CapabilityVersion(minCap) >=                       \
                      ::mongo::extension::CapabilityVersion::legacyCapability(),         \
                  "Adapter capability bounds start before the first supported version"); \
    static_assert(::mongo::extension::CapabilityVersion(maxCap) >=                       \
                      ::mongo::extension::CapabilityVersion(minCap),                     \
                  "Adapter capability bounds end before they start");                    \
    using MongoExtensionAdapterCapabilityBoundsTag_t = void;                             \
    static constexpr ::mongo::extension::CapabilityBounds kCapabilityBounds {            \
        ::mongo::extension::CapabilityVersion(minCap),                                   \
            ::mongo::extension::CapabilityVersion(maxCap)                                \
    }

#define MONGO_EXTENSION_ADAPTER_ACTIVE_CAPABILITY_BOUNDS(minCap) \
    MONGO_EXTENSION_ADAPTER_CAPABILITY_BOUNDS(                   \
        minCap, ::mongo::extension::CapabilityVersion::latestCapability())

#define MONGO_EXTENSION_ADAPTER_ACTIVE_BASELINE_CAPABILITY_BOUNDS() \
    MONGO_EXTENSION_ADAPTER_ACTIVE_CAPABILITY_BOUNDS(               \
        ::mongo::extension::CapabilityVersion::legacyCapability())

namespace mongo::extension {

/**
 * Satisfied by an adapter whose 'kCapabilityBounds' was declared with one of the
 * MONGO_EXTENSION_ADAPTER_*_CAPABILITY_BOUNDS macros.
 */
template <typename T>
concept DeclaresCapabilityBounds = requires {
    typename T::MongoExtensionAdapterCapabilityBoundsTag_t;
    { T::kCapabilityBounds } -> std::convertible_to<const CapabilityBounds&>;
};

/**
 * Base of every adapter: a C++ class that implements a C API type from public/api.h and is handed
 * across the API boundary as a pointer to that type. This is the adapter-side counterpart of
 * VTableAPI, which wraps a C API pointer for the side that calls through it.
 *
 * There are three adapter bases:
 *
 *   - CApiAdapter: stores no version. Appropriate when every instance in the process runs at the
 *     same version, or when the adapter behaves the same at every version. This covers all
 *     extension-side adapters, since an extension negotiates once and reads its version from
 *     sdk/negotiated_capability.h, and version-independent host adapters.
 *
 *   - CapabilityAdapter: stores the version each instance was created at, readable in trampolines
 *     through _capabilityOf(self). Appropriate when instances can run at different versions, which
 *     is the usual host case since each loaded extension negotiates its own version. Examples: most
 *     host adapters.
 *
 *   - PerVersionAdapter: takes the version as a template parameter, with one instance per version
 *     looked up through getNegotiatedVersionInstance (per_version_adapter.h). Appropriate when
 *     instances can run at different versions but the vtable entries receive no 'self', so there
 *     is no instance to store the version on. Examples: HostServicesAdapter, LoggerAdapter,
 *     ExtensionStatusOK.
 *
 * Every adapter must declare the capability range it implements, with one of the
 * MONGO_EXTENSION_ADAPTER_*_CAPABILITY_BOUNDS macros above:
 *
 *     MONGO_EXTENSION_ADAPTER_ACTIVE_BASELINE_CAPABILITY_BOUNDS();
 *
 * This is checked at compile time. The declaration intentionally lives on the adapter rather than
 * being read from the C type's MONGO_EXTENSION_DECLARE_*_CAPABILITY_BOUNDS declaration, which is
 * often on the other side of the host/extension split and not visible here. To keep the two from
 * drifting, sdk/tests/adapter_bounds_test.cpp asserts that they agree; add new adapters there.
 *
 * Layout. The C side reads the 'CType' subobject through the pointer it is given, and both sides
 * convert between 'CType*' and 'Derived*'. Two independent safeguards keep that correct:
 *   - Conversions use static_cast, which applies the base's offset itself and so is correct
 *     whatever the layout. It requires 'CType' to be a non-virtual base. Do not use
 *     reinterpret_cast: adapters are not standard-layout, so the standard does not make the two
 *     pointers interconvertible.
 *   - 'Derived' is not polymorphic and 'CType' is its first base, so the 'CType' subobject sits at
 *     offset 0 and the two pointers share an address. This is an ABI property rather than a
 *     language guarantee, and only matters to code that bypasses the type system, such as a round
 *     trip through void*.
 * None of the adapter bases declares virtual functions, and each puts 'CType' first. The
 * non-virtual base and non-polymorphic conditions, plus the bounds declaration, are checked by
 * static_asserts below. Base order, the ban on reinterpret_cast, and that every adapter derives
 * from one of these bases rather than from the C type directly cannot be checked in C++, and are
 * left to review.
 */
template <typename Derived, typename CType>
class CApiAdapter : public CType {
    static_assert(std::is_standard_layout_v<CType>, "C API types must be plain C structs");
    static_assert(!std::is_polymorphic_v<CType>, "C API types must not be polymorphic");

public:
    using CApi_t = CType;
    using VTable_t = std::remove_pointer_t<decltype(std::declval<CType>().vtable)>;

protected:
    // 'rest' initializes any fields that follow the vtable pointer in 'CType'.
    template <typename... Rest>
    constexpr explicit CApiAdapter(VTable_t* vtable, Rest&&... rest)
        : CType{vtable, std::forward<Rest>(rest)...} {
        static_assert(DeclaresCapabilityBounds<Derived>,
                      "Adapters must declare the capability range they implement with one of the "
                      "MONGO_EXTENSION_ADAPTER_*_CAPABILITY_BOUNDS macros");
        static_assert(std::is_base_of_v<CApiAdapter, Derived>,
                      "CApiAdapter's first template argument must be the deriving class");
        static_assert(!std::is_polymorphic_v<Derived>,
                      "Adapters must not be polymorphic: a vptr would displace the C API struct "
                      "from offset 0");
        static_assert(
            requires(CType* p) { static_cast<Derived*>(p); },
            "The C API struct must be an unambiguous, non-virtual base of the adapter");
    }

    ~CApiAdapter() = default;
};

/**
 * Adapter whose instances can be created at different negotiated versions within one process, and
 * whose vtable entries receive a 'self' pointer: in practice, objects the host creates for an
 * extension. Stores the version the instance was created at, checks it against the adapter's
 * declared bounds, and exposes it to trampolines through _capabilityOf().
 *
 * Adapters used only on the extension side should not use this: the library negotiates once, so
 * the version is the same for every object and is available from sdk/negotiated_capability.h. Use
 * CApiAdapter. The exception is shared types both sides create (i.e ExtensionGenericStatus) which
 * must carry a per-instance version for the host's sake.
 */
template <typename Derived, typename CType>
class CapabilityAdapter : public CApiAdapter<Derived, CType> {
    using Base = CApiAdapter<Derived, CType>;

public:
    using typename Base::VTable_t;

    constexpr const CapabilityVersion& getCapabilityVersion() const {
        return _capability;
    }

protected:
    template <typename... Rest>
    CapabilityAdapter(const CapabilityVersion& capability, VTable_t* vtable, Rest&&... rest)
        : Base(vtable, std::forward<Rest>(rest)...), _capability(capability) {
        tassert(14178101,
                fmt::format("Adapter constructed with capability version {}, outside its "
                            "supported range [{}, {}]",
                            _capability.toString(),
                            Derived::kCapabilityBounds.min().toString(),
                            Derived::kCapabilityBounds.max().toString()),
                Derived::kCapabilityBounds.isSupported(_capability));
    }

    ~CapabilityAdapter() = default;

    // For trampolines: the capability version of the adapter behind a C API 'self' pointer.
    static const CapabilityVersion& _capabilityOf(const CType* self) noexcept {
        return static_cast<const CapabilityAdapter*>(self)->_capability;
    }

private:
    const CapabilityVersion _capability;
};

/**
 * Adapter whose instances are needed at different negotiated versions within one process, but
 * whose vtable entries receive no 'self' pointer, so no instance can carry the version for them.
 * The version is baked into the type instead. One instantiation exists per negotiable version,
 * vended by getNegotiatedVersionInstance (per_version_adapter.h), which only instantiates versions
 * inside 'Derived::kCapabilityBounds'.
 *
 * Derived classes are themselves templates over 'kPacked', so they must bring 'kCapability' into
 * scope with 'using Base::kCapability;'.
 */
template <typename Derived, typename CType, uint32_t kPacked>
class PerVersionAdapter : public CApiAdapter<Derived, CType> {
    using Base = CApiAdapter<Derived, CType>;

public:
    using typename Base::VTable_t;

    static constexpr CapabilityVersion kCapability = CapabilityVersion::fromPackedValue(kPacked);

protected:
    template <typename... Rest>
    constexpr explicit PerVersionAdapter(VTable_t* vtable, Rest&&... rest)
        : Base(vtable, std::forward<Rest>(rest)...) {
        static_assert(Derived::kCapabilityBounds.isSupported(kCapability),
                      "PerVersionAdapter instantiated for a version outside the adapter's "
                      "declared capability bounds");
    }

    ~PerVersionAdapter() = default;
};

}  // namespace mongo::extension
