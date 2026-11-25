// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0
#pragma once
#include "mongo/db/extension/shared/extension_version.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/modules.h"

#include <memory>

namespace mongo::extension {

// Template helper to map our C API Type to a Cpp API implementation.
template <typename T>
struct c_api_to_cpp_api {
    using CppApi_t = T;  // default case.
};

template <typename T, bool>
class Handle;

template <typename T>
struct c_api_to_min_supported_capability
    : std::integral_constant<uint32_t,
                             static_cast<uint32_t>(CapabilityVersion::legacyCapability())> {};

template <typename T>
struct c_api_to_max_supported_capability
    : std::integral_constant<uint32_t,
                             static_cast<uint32_t>(CapabilityVersion::latestCapability())> {};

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
 * Implementations of the API type are required to define the two additional type traits:
 *     1) c_api_to_min_supported_capability: The minimum capabilityVersion that this VTableAPI->API
 *        mapping supports.
 *     2) c_api_to_max_supported_capability: The maximum capabilityVersion that this
 *        VTableAPI->API mapping supports.
 *
 * These values are used for a consistency check at runtime to ensure the negotiated version is
 * valid with the requested VTableAPI type.
 */
template <typename T, typename API = c_api_to_cpp_api<T>::CppApi_t>
class VTableAPI {
public:
    using VTablePtr_t = decltype(std::declval<T>().vtable);
    using VTable_t = typename std::remove_pointer<VTablePtr_t>::type;
    static constexpr CapabilityVersion kMinSupportedCapability =
        CapabilityVersion::fromPackedValue(c_api_to_min_supported_capability<T>::value);
    static constexpr CapabilityVersion kMaxSupportedCapability =
        CapabilityVersion::fromPackedValue(c_api_to_max_supported_capability<T>::value);
    // TODO SERVER-136919: Remove/adapt static assertions once all VTable impls have implemented
    // the type traits.
    static_assert(kMinSupportedCapability >= CapabilityVersion::legacyCapability());
    static_assert(kMaxSupportedCapability >= kMinSupportedCapability);

    // TODO SERVER-136919: Remove default value for capabilityVersion. For the time being, use a
    // default parameter to limit the size of this initial change to the VTableAPI/Handle framework.
    VTableAPI(T* ptr, CapabilityVersion capabilityVersion = CapabilityVersion::latestCapability())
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
        return capabilityVersion >= kMinSupportedCapability &&
            capabilityVersion <= kMaxSupportedCapability;
    }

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
    // TODO SERVER-136919: Remove default value for capabilityVersion. For the time being, use a
    // default parameter to limit the size of this initial change to the VTableAPI/Handle framework.
    Handle(T* ptr, const CapabilityVersion& capability = CapabilityVersion::legacyCapability())
        : _ptr(ptr), _api(const_cast<std::remove_const_t<T>*>(ptr), capability) {
        if constexpr (IsOwned) {
            _assertValidDestroy();
        }
    }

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
