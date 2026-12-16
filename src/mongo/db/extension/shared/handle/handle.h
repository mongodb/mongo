// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0
#pragma once
#include "mongo/db/extension/shared/extension_version.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/modules.h"

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <type_traits>

namespace mongo::extension {

// Template helper to map our C API Type to a Cpp API implementation.
template <typename T>
struct c_api_to_cpp_api {
    using CppApi_t = T;  // default case.
};

template <typename T, bool>
class Handle;

/**
 * The capability range supported for a C API type. Both traits are declared but intentionally left
 * undefined: every type wrapped by a VTableAPI must declare its own bounds, so that a type whose
 * range is never considered is a compile error rather than a silent assumption. Declare them with
 * one of the MONGO_EXTENSION_DECLARE_*_CAPABILITY_BOUNDS macros below.
 *
 * Every specialization must derive from std::integral_constant<uint32_t, packedVersion>.
 * The MONGO_EXTENSION_DECLARE_*_CAPABILITY_BOUNDS macros should be used to declare bounds, since
 * they guarantee this constraint.
 */
template <typename T>
struct c_api_to_min_supported_capability;

template <typename T>
struct c_api_to_max_supported_capability;

/**
 * A capability bound trait is shaped as std::integral_constant<uint32_t, packedVersion>.
 */
template <typename Trait>
concept PackedCapabilityTrait = requires { Trait::value; } &&
    std::derived_from<Trait, std::integral_constant<uint32_t, Trait::value>>;

/**
 * Declares the capability range [minCap, maxCap] supported for 'CType'. Must appear in the same
 * header as the type's c_api_to_cpp_api specialization, and at namespace scope in
 * mongo::extension, so that every translation unit which can instantiate VTableAPI<CType> sees the
 * same bounds.
 *
 * 'minCap' is the version in which the type was introduced. 'maxCap' is the last version that
 * supports it, which for every type still in use is CapabilityVersion::latestCapability().
 */
#define MONGO_EXTENSION_DECLARE_CAPABILITY_BOUNDS(CType, minCap, maxCap)                        \
    static_assert(CapabilityVersion(minCap) >= CapabilityVersion::legacyCapability(),           \
                  "capability bounds for " #CType " start before the first supported version"); \
    static_assert(CapabilityVersion(maxCap) >= CapabilityVersion(minCap),                       \
                  "capability bounds for " #CType " end before they start");                    \
                                                                                                \
    template <>                                                                                 \
    struct c_api_to_min_supported_capability<CType>                                             \
        : std::integral_constant<uint32_t, static_cast<uint32_t>(minCap)> {};                   \
                                                                                                \
    template <>                                                                                 \
    struct c_api_to_max_supported_capability<CType>                                             \
        : std::integral_constant<uint32_t, static_cast<uint32_t>(maxCap)> {}

/**
 * Declares an active type: one supported from 'minCap' through whatever the newest capability is.
 * Prefer this to MONGO_EXTENSION_DECLARE_CAPABILITY_BOUNDS, which provides an explicit 'maxCap'
 * which might be more appropriate for a type that's been retired.
 */
#define MONGO_EXTENSION_DECLARE_ACTIVE_CAPABILITY_BOUNDS(CType, minCap) \
    MONGO_EXTENSION_DECLARE_CAPABILITY_BOUNDS(CType, minCap, CapabilityVersion::latestCapability())

/**
 * Declares an active type that has existed since the first released API version. Use this instead
 * of spelling out CapabilityVersion::legacyCapability() at a declaration, so that any remaining
 * direct use of legacyCapability() is a deliberate one.
 *
 * Choosing a declaration macro:
 *   - MONGO_EXTENSION_DECLARE_ACTIVE_BASELINE_CAPABILITY_BOUNDS(CType): in every released version.
 *   - MONGO_EXTENSION_DECLARE_ACTIVE_CAPABILITY_BOUNDS(CType, minCap): added in 'minCap'.
 *   - MONGO_EXTENSION_DECLARE_CAPABILITY_BOUNDS(CType, minCap, maxCap): retired after 'maxCap'.
 */
#define MONGO_EXTENSION_DECLARE_ACTIVE_BASELINE_CAPABILITY_BOUNDS(CType) \
    MONGO_EXTENSION_DECLARE_ACTIVE_CAPABILITY_BOUNDS(CType, CapabilityVersion::legacyCapability())

/**
 * The range declared for 'CType' by one of the MONGO_EXTENSION_DECLARE_*_CAPABILITY_BOUNDS macros,
 * as a value. VTableAPI uses it for the handle side's supported range.
 *
 * Adapters do not take their range from here. They must declare it with one of the
 * MONGO_EXTENSION_ADAPTER_*_CAPABILITY_BOUNDS macros in shared/c_api_adapter.h, which CApiAdapter
 * enforces. This is because a VTableAPI's bounds typically live on the other side of the
 * host/extension split and are not visible to the adapter. To keep each adapter and its handle in
 * sync, sdk/tests/adapter_bounds_test.cpp compares each adapter's range against this one.
 */
template <typename CType>
constexpr CapabilityBounds capabilityBoundsFor() {
    return CapabilityBounds(
        CapabilityVersion::fromPackedValue(c_api_to_min_supported_capability<CType>::value),
        CapabilityVersion::fromPackedValue(c_api_to_max_supported_capability<CType>::value));
}

/**
 * VTableAPI is a wrapper around a pointer that implements a C API via a vtable pointer.
 * VTableAPI abstracts access to the C API instance pointer, as well as its vtable.
 * It is important to note that VTableAPI does not take care of any ownership semantics of a
 * pointer. Any pointer provided to the VTableAPI constructor must be guaranteed to be kept
 * consistent for the entire lifetime of the VTableAPI object.
 *
 * In order to safely access a C API with a vtable, all such C API pointers must be accessed via a
 * VTableAPI implementation. Implementers must first create a template specialization for their C
 * API type (i.e VTableAPI<MyCApiType>), and implement the c_api_to_cpp_api type trait, which maps
 * the C API type to the VTableAPI implementation.
 *
 * When a VTableAPI object is instantiated, the static method assertVTableConstraints() is called.
 * Implementors of the VTableAPI specialization must implement this static method correctly,
 * ensuring all the vtable entries they expect to be present are valid.
 *
 * A VTableAPI object must always be provided with its associated CapabilityVersion. The
 * CapabilityVersion encodes the negotiated api major and minor version negotiated between the host
 * and the extension. VTableAPI is responsible for using the CapabilityVersion to determine what
 * methods to call. The CapabilityVersion must be propagated by all objects interacting with the
 * extension, since all api boundary objects must be aware of the agreed upon version at runtime.
 *
 * Implementations of the API type must also declare the capability range the VTableAPI->API
 * mapping supports, via one of the MONGO_EXTENSION_DECLARE_*_CAPABILITY_BOUNDS macros.
 *
 * These values are used for a consistency check at runtime to ensure the negotiated version is
 * valid with the requested VTableAPI type.
 */
template <typename T, typename API = c_api_to_cpp_api<T>::CppApi_t>
class VTableAPI {
public:
    using VTablePtr_t = decltype(std::declval<T>().vtable);
    using VTable_t = typename std::remove_pointer<VTablePtr_t>::type;
    static_assert(PackedCapabilityTrait<c_api_to_min_supported_capability<T>>,
                  "Declare capability bounds for this C API type with "
                  "MONGO_EXTENSION_DECLARE_*_CAPABILITY_BOUNDS");
    static_assert(PackedCapabilityTrait<c_api_to_max_supported_capability<T>>,
                  "Declare capability bounds for this C API type with "
                  "MONGO_EXTENSION_DECLARE_*_CAPABILITY_BOUNDS");
    static constexpr CapabilityBounds kCapabilityBounds = capabilityBoundsFor<T>();
    static constexpr CapabilityVersion kMinSupportedCapability = kCapabilityBounds.min();
    static constexpr CapabilityVersion kMaxSupportedCapability = kCapabilityBounds.max();
    // No type predates the first released API version, and no type may declare an upper bound
    // below the version that introduced it.
    static_assert(kMinSupportedCapability >= CapabilityVersion::legacyCapability(),
                  "Capability bounds for this C API type start before the first supported version");
    static_assert(kMaxSupportedCapability >= kMinSupportedCapability,
                  "Capability bounds for this C API type end before they start");

    VTableAPI(T* ptr, CapabilityVersion capabilityVersion)
        : _ptr(ptr), _capability(capabilityVersion) {
        _assertValidVTable();
    }
    ~VTableAPI() = default;

    VTableAPI(const VTableAPI& other) : _ptr(other._ptr), _capability(other._capability) {
        _assertValidVTable();
    }

    VTableAPI& operator=(const VTableAPI& other) {
        if (this != &other) {
            _ptr = other._ptr;
            _capability = other._capability;
            _assertValidVTable();
        }
        return *this;
    }

    VTableAPI(VTableAPI&& other)
        : _ptr(std::exchange(other._ptr, nullptr)),
          _capability(std::exchange(other._capability, CapabilityVersion::zeroCapability())) {
        _assertValidVTable();
    }

    VTableAPI& operator=(VTableAPI&& other) {
        _ptr = std::exchange(other._ptr, nullptr);
        _capability = std::exchange(other._capability, CapabilityVersion::zeroCapability());
        _assertValidVTable();
        return *this;
    }

    const T* get() const {
        return _ptr;
    }

    T* get() {
        return _ptr;
    }

    // Specializations of this class must implement this function to confirm the vtable is valid on
    // the API.
    static void assertVTableConstraints(const VTable_t& vtable,
                                        const CapabilityVersion& capability) = delete;

    void assertValid() const {
        tassert(10596403, "Invalid VTable API", _ptr != nullptr);
    }

    static constexpr bool isSupported(const CapabilityVersion& capabilityVersion) {
        return kCapabilityBounds.isSupported(capabilityVersion);
    }

    // Returns the CapabilityVersion negotiated for the underlying object. If the handle is null
    // (including moved-from or released), this returns zeroCapability(), which carries no meaning
    // and must not be propagated. zeroCapability() is below every type's minimum supported
    // capability (see the static_assert above), so pairing it with a non-null pointer is rejected
    // by _assertValidVTable().
    const CapabilityVersion& getCapabilityVersion() const {
        return _capability;
    }

protected:
    VTable_t& _vtable() const {
        assertValid();
        tassert(ErrorCodes::InvalidExtensionVTable, "Invalid vtable ptr!", _ptr->vtable != nullptr);
        return *(_ptr->vtable);
    }

    // Called from the constructor, copy, and move paths (not just construction), so a
    // misconfigured vtable is caught as soon as any wrapper referencing it is created, rather than
    // at the point of first use.
    void _assertValidVTable() const {
        if (_ptr) {
            tassert(ErrorCodes::ExtensionUnsupportedCapabilityVersion,
                    fmt::format("Provided CapabilityVersion {} is not supported by the requested "
                                "API (supported range: [{}, {}])",
                                _capability.toString(),
                                kMinSupportedCapability.toString(),
                                kMaxSupportedCapability.toString()),
                    isSupported(_capability));
            API::assertVTableConstraints(_vtable(), _capability);
        }
    }

private:
    T* _ptr;
    CapabilityVersion _capability;
};

/**
 * Handle is a wrapper around a pointer to an extension C API type, allocated on the other side of
 * the API boundary, whose ownership can be transferred across the API boundary.
 * Whether or not Handle assumes ownership of the pointer is determined by the IsOwned template
 * parameter.
 *
 * When IsOwned is true, the pointer is owned by a unique_ptr and automatically deallocates the
 * associated memory when the Handle goes out of scope.
 * When IsOwned is false, Handle does not perform any deallocation when it goes out of scope.
 *
 * The C API type must have a vtable member. Under the hood, Handle holds a VTableAPI
 * member which is responsible for abstracting the vtable access for the pointer's C API.
 * Implementers are responsible for providing a template specialization for the VTableAPI according
 * to the C API's requirements.
 *
 * Handle does not expose the underlying VTableAPI, with the exception of via the -> operator. This
 * was done on purpose, as exposing the underlying VTableAPI as a reference which could be bound to
 * an l-value might open us up to situations in which the Handle's VTableAPI is accidentally mutated
 * via a copy or move constructor, leaving the original owning Handle with an invalid VTableAPI.
 *
 * Very important note on const-correctness: When we determine the VTableAPI type, we remove the
 * constness of the original template parameter. This is done so that we can use a single VTableAPI
 * implementation for each C API type, otherwise we would need a specialization for const and
 * non-const variants. While our actual VTableAPI member does not respect the logical constness,
 * we re-apply the originally intended logical constness on the VTableAPI pointer we return via the
 * the -> operators.
 *
 */
template <typename T, bool IsOwned>
class Handle final {
public:
    struct ExtensionObjectDeleter {
        template <typename E>
        static void destroyExtensionObj(E* extensionObj) {
            // If we don't have a valid vtable entry for destruction, we silently leak
            // intentionally. The alternative would be to prevent adopting the pointer until we have
            // validated the destroy slot, but that would require adding guards at every Handle
            // construction site. Instead, the Handle takes ownership when the pointer is passed in,
            // and the caller must no longer manage the memory.
            if (extensionObj && extensionObj->vtable && extensionObj->vtable->destroy) {
                extensionObj->vtable->destroy(extensionObj);
            }
        }

        template <typename E>
        void operator()(E* extensionObj) {
            destroyExtensionObj(extensionObj);
        }
    };

    using ExtensionObjectOwnedPtr = std::unique_ptr<T, ExtensionObjectDeleter>;

    using UnderlyingPtr_t = typename std::conditional_t<IsOwned, ExtensionObjectOwnedPtr, T*>;

    // Extract the CppApi type without constness so we can use a single VTableAPI
    // specialization for each C API type regardless of constness of the Handle param.
    using CppApi_t = c_api_to_cpp_api<std::remove_const_t<T>>::CppApi_t;

    // Ensure any instantiation of Handle has a properly defined mapping.
    static_assert(!std::is_same_v<T, CppApi_t>);

    Handle(T* ptr, const CapabilityVersion& capability)
        : _ptr(ptr), _api(const_cast<std::remove_const_t<T>*>(ptr), capability) {
        if constexpr (IsOwned) {
            _assertValidDestroy();
        }
    }

    /**
     * Constructs a null handle. A null handle has no underlying object and therefore carries no
     * meaningful capability version, so we use the zero capability.
     */
    Handle(std::nullptr_t) : Handle(nullptr, CapabilityVersion::zeroCapability()) {}

    ~Handle() {}

    // Move only semantics if IsOwned = true.
    // Conditionally enable the copy constructor/assignment using a concept.
    Handle(const Handle& other)
    requires std::copy_constructible<UnderlyingPtr_t>
        : _ptr(other._ptr), _api(other._api) {
        if constexpr (IsOwned) {
            _assertValidDestroy();
        }
    }

    Handle& operator=(const Handle& other)
    requires std::copy_constructible<UnderlyingPtr_t>
    {
        _ptr = other._ptr;
        _api = other._api;
        if constexpr (IsOwned) {
            _assertValidDestroy();
        }
        return *this;
    }

    Handle(Handle&& other) : _ptr(std::move(other._ptr)), _api(std::move(other._api)) {
        if constexpr (IsOwned) {
            _assertValidDestroy();
        } else {
            other._ptr = nullptr;
        }
    }

    Handle& operator=(Handle&& other) {
        _ptr = std::move(other._ptr);
        _api = std::move(other._api);
        if constexpr (IsOwned) {
            _assertValidDestroy();
        } else {
            other._ptr = nullptr;
        }
        return *this;
    }

    bool isValid() const {
        return get() != nullptr;
    }

    T* get() const {
        if constexpr (std::is_same_v<UnderlyingPtr_t, ExtensionObjectOwnedPtr>) {
            return _ptr.get();
        } else {
            return _ptr;
        }
    }

    T* release() {
        _api = CppApi_t(nullptr, CapabilityVersion::zeroCapability());
        if constexpr (std::is_same_v<UnderlyingPtr_t, ExtensionObjectOwnedPtr>) {
            return _ptr.release();
        } else {
            return std::exchange(_ptr, nullptr);
        }
    }

    /**
     * When exposing the underlying VTableAPI to invocations on the handle, return the logically
     * const version of the C API.
     * For example consider the following example:
     * C API: FooC
     * CPP API: FooVTable
     * If we instantiate the template with Handle<const FooC>, the intention to create a
     * logically const FooC. To simplify our template implementation such that we can use a single
     * VTableAPI specialization for both const/non-const, our VTableAPI member will be
     * non-const, but we only expose the logically const version of the VTableAPI. This way, callers
     * on the VTableAPI are bound to the originally intended logical-constness.
     */
    using LogicalConstCppApi_t = std::conditional_t<std::is_const_v<T>, const CppApi_t, CppApi_t>;
    LogicalConstCppApi_t* operator->() {
        return &_api;
    }

    const LogicalConstCppApi_t* operator->() const {
        return &_api;
    }

    static constexpr bool isSupported(const CapabilityVersion& capabilityVersion) {
        return CppApi_t::isSupported(capabilityVersion);
    }

private:
    void _assertValidDestroy() {
        if (_ptr) {
            tassert(ErrorCodes::InvalidExtensionVTable,
                    "OwnedHandle's vtable is null",
                    _ptr->vtable != nullptr);
            tassert(ErrorCodes::InvalidExtensionVTable,
                    "OwnedHandle's vtable 'destroy' is null",
                    _ptr->vtable->destroy != nullptr);
        }
    }

    UnderlyingPtr_t _ptr;
    CppApi_t _api;
};

/**
 * OwnedHandle is a move-only wrapper around a raw pointer allocated by either the host or the
 * extension, whose ownership has been transferred to the other side. OwnedHandle acts as a wrapper
 * that abstracts the vtable and underlying pointer, and makes sure to destroy the associated
 * pointer when it goes out of scope.
 *
 * We use 'new' for allocating owned handles in the heap instead of the 'make_unique().release()'
 * pattern since we're not taking advantage of unique pointers but rather we rely on the scope for
 * destroying the pointer.
 */
template <typename T>
using OwnedHandle = Handle<T, true>;

/**
 * UnownedHandle is a wrapper around a raw pointer allocated by the either the host or the
 * extension, whose ownership has not been transferred to the other side. UnownedHandle acts as a
 * wrapper that abstracts the vtable and underlying pointer, but does not destroy the pointer when
 * it goes out of scope.
 *
 * We should NOT use 'new' for allocating unowned handles since keeping the unique pointer from
 * 'make_unique()' makes it more explicit that whichever side allocates the handle needs to also
 * take care of destroying the underlying pointer.
 */
template <typename T>
using UnownedHandle = Handle<T, false>;
}  // namespace mongo::extension
