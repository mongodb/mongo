// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0
#include "mongo/db/extension/shared/handle/handle.h"

#include "mongo/unittest/death_test.h"
#include "mongo/unittest/unittest.h"

#include <memory>

namespace mongo::extension {

/**
 * DestroyableCAPI is an abstraction that allows an object that crosses the extension API boundary.
 */
struct DestroyableCAPI {
    const struct DestroyableVTable* const vtable;
};

/**
 * Virtual function table for MongoExtensionStatus.
 */
struct DestroyableVTable {
    /**
     * Destroy `DestroyableCAPI` and free all associated resources.
     */
    void (*destroy)(DestroyableCAPI* ptr);
};

/**
 * DestroyableImpl is an implementation for a DestroyableCAPI by the extension side of the API.
 */
class DestroyableImpl final : public DestroyableCAPI {
public:
    static const DestroyableVTable VTABLE;

    explicit DestroyableImpl() : DestroyableCAPI(&VTABLE) {};
    ~DestroyableImpl() {
        ++sDestroyCount;
    };

    static size_t getDestroyCount() {
        return sDestroyCount;
    }

    static void resetDestroyCount() {
        sDestroyCount = 0;
    }

    static void destroy(DestroyableCAPI* ptr) {
        delete reinterpret_cast<DestroyableImpl*>(ptr);
    }

private:
    static inline size_t sDestroyCount = 0;
};


const DestroyableVTable DestroyableImpl::VTABLE =
    DestroyableVTable{.destroy = &DestroyableImpl::destroy};

class DestroyableAPI;

template <>
struct c_api_to_cpp_api<DestroyableCAPI> {
    using CppApi_t = DestroyableAPI;
};

MONGO_EXTENSION_DECLARE_ACTIVE_BASELINE_CAPABILITY_BOUNDS(DestroyableCAPI);

class DestroyableAPI : public VTableAPI<DestroyableCAPI> {
public:
    explicit DestroyableAPI(DestroyableCAPI* ptr, const CapabilityVersion& capability)
        : VTableAPI<DestroyableCAPI>(ptr, capability) {}
    static void assertVTableConstraints(const VTable_t&, const CapabilityVersion&) {}
};


using OwnedDestroyableHandle = OwnedHandle<DestroyableCAPI>;
using UnownedDestroyableHandle = UnownedHandle<DestroyableCAPI>;

using UnownedConstDestroyableHandle = UnownedHandle<const DestroyableCAPI>;

namespace {

constexpr CapabilityVersion kTestCapability = CapabilityVersion::legacyCapability();

// A handle cannot be built without naming the version it was negotiated at. Without this, a
// construction site that forgets to propagate the negotiated version compiles and silently claims
// some other version at runtime.
static_assert(!std::is_constructible_v<OwnedDestroyableHandle, DestroyableCAPI*>);
static_assert(!std::is_constructible_v<UnownedDestroyableHandle, DestroyableCAPI*>);
static_assert(!std::is_constructible_v<UnownedConstDestroyableHandle, const DestroyableCAPI*>);
static_assert(!std::is_constructible_v<DestroyableAPI, DestroyableCAPI*>);
static_assert(std::is_constructible_v<OwnedDestroyableHandle, DestroyableCAPI*, CapabilityVersion>);

// A null handle has no version to carry, so nullptr alone is enough, but a non-null raw pointer
// must still be paired with a version.
static_assert(std::is_constructible_v<OwnedDestroyableHandle, std::nullptr_t>);
static_assert(std::is_constructible_v<UnownedDestroyableHandle, std::nullptr_t>);
static_assert(std::is_constructible_v<UnownedConstDestroyableHandle, std::nullptr_t>);
static_assert(std::is_convertible_v<std::nullptr_t, OwnedDestroyableHandle>);

// A capability bound trait must be a std::integral_constant<uint32_t, ...>. The declared traits
// satisfy it, and traits of the wrong shape do not.
struct WrongValueTypeTrait : std::integral_constant<int, 1> {};
struct NoValueTrait {};
struct NotAnIntegralConstantTrait {
    static constexpr uint32_t value = 1;
};
static_assert(PackedCapabilityTrait<c_api_to_min_supported_capability<DestroyableCAPI>>);
static_assert(PackedCapabilityTrait<c_api_to_max_supported_capability<DestroyableCAPI>>);
static_assert(!PackedCapabilityTrait<WrongValueTypeTrait>);
static_assert(!PackedCapabilityTrait<NoValueTrait>);
static_assert(!PackedCapabilityTrait<NotAnIntegralConstantTrait>);

// The declared range is readable as a value, and matches the open-ended baseline range.
static_assert(
    capabilityBoundsFor<DestroyableCAPI>().isSupported(CapabilityVersion::legacyCapability()));
static_assert(
    capabilityBoundsFor<DestroyableCAPI>().isSupported(CapabilityVersion::latestCapability()));
static_assert(
    !capabilityBoundsFor<DestroyableCAPI>().isSupported(CapabilityVersion::zeroCapability()));
static_assert(
    CapabilityBounds::activeBaseline().isSupported(CapabilityVersion::legacyCapability()));
static_assert(
    CapabilityBounds::activeBaseline().isSupported(CapabilityVersion::latestCapability()));
static_assert(!CapabilityBounds::activeBaseline().isSupported(CapabilityVersion::zeroCapability()));

TEST(HandleTest, ownedHandleMoveAndDestroy) {
    DestroyableImpl::resetDestroyCount();
    OwnedDestroyableHandle handle(new DestroyableImpl(), kTestCapability);
    ASSERT_EQUALS(DestroyableImpl::getDestroyCount(), 0);
    handle->assertValid();
    {
        // Create invalid handle, which we will move our valid handle into.
        OwnedDestroyableHandle targetHandle(nullptr);
        ASSERT_EQUALS(DestroyableImpl::getDestroyCount(), 0);
        ASSERT_FALSE(targetHandle.isValid());

        targetHandle = std::move(handle);
        // Ensure moved from handle is now invalid, and target handle is valid.
        ASSERT_TRUE(targetHandle.isValid());
        ASSERT_FALSE(handle.isValid());  // NOLINT(bugprone-use-after-move)
        ASSERT_EQUALS(DestroyableImpl::getDestroyCount(), 0);

        // Reassign to invalid handle, should call destroy.
        targetHandle = OwnedDestroyableHandle(nullptr);
        ASSERT_FALSE(targetHandle.isValid());
        ASSERT_EQUALS(DestroyableImpl::getDestroyCount(), 1);
    }

    {
        OwnedDestroyableHandle targetHandle(nullptr);
        auto destroyableImpl = std::make_unique<DestroyableImpl>();
        const auto* destroyableImplPtr = destroyableImpl.get();
        ASSERT_TRUE(destroyableImplPtr != nullptr);
        targetHandle = OwnedDestroyableHandle(destroyableImpl.release(), kTestCapability);
        ASSERT_EQUALS(DestroyableImpl::getDestroyCount(), 1);
        ASSERT_TRUE(targetHandle.isValid());
        // targetHandle goes out of scope, should call destroy and increment the count.
    }
    ASSERT_EQUALS(DestroyableImpl::getDestroyCount(), 2);
}

TEST(HandleTest, ownedHandleMoveAndDestroyConst) {
    DestroyableImpl::resetDestroyCount();
    OwnedDestroyableHandle ownedHandle(new DestroyableImpl(), kTestCapability);

    UnownedConstDestroyableHandle handle(ownedHandle.get(), kTestCapability);
    ASSERT_EQUALS(DestroyableImpl::getDestroyCount(), 0);
    handle->assertValid();
    {
        // Create invalid handle, which we will move our valid handle into.
        UnownedConstDestroyableHandle targetHandle(nullptr);
        ASSERT_EQUALS(DestroyableImpl::getDestroyCount(), 0);
        ASSERT_FALSE(targetHandle.isValid());

        targetHandle = std::move(handle);
        // Ensure moved from handle is now invalid, and target handle is valid.
        ASSERT_TRUE(targetHandle.isValid());
        ASSERT_FALSE(handle.isValid());  // NOLINT(bugprone-use-after-move)
        ASSERT_EQUALS(DestroyableImpl::getDestroyCount(), 0);

        // Reassign to invalid handle, should not call destroy.
        targetHandle = UnownedConstDestroyableHandle(nullptr);
        ASSERT_FALSE(targetHandle.isValid());
        ASSERT_EQUALS(DestroyableImpl::getDestroyCount(), 0);
    }
    ASSERT_EQUALS(DestroyableImpl::getDestroyCount(), 0);
}

TEST(HandleTest, nullptrConstructorBuildsInvalidHandleWithZeroCapability) {
    DestroyableImpl::resetDestroyCount();
    {
        OwnedDestroyableHandle owned(nullptr);
        ASSERT_FALSE(owned.isValid());
        ASSERT_TRUE(owned.get() == nullptr);
        ASSERT_EQUALS(owned->getCapabilityVersion(), CapabilityVersion::zeroCapability());

        UnownedDestroyableHandle unowned{nullptr};
        ASSERT_FALSE(unowned.isValid());
        ASSERT_EQUALS(unowned->getCapabilityVersion(), CapabilityVersion::zeroCapability());

        UnownedConstDestroyableHandle unownedConst = nullptr;
        ASSERT_FALSE(unownedConst.isValid());
        ASSERT_EQUALS(unownedConst->getCapabilityVersion(), CapabilityVersion::zeroCapability());
    }
    // Destroying null handles must not invoke the extension's destroy.
    ASSERT_EQUALS(DestroyableImpl::getDestroyCount(), 0);
}

TEST(HandleTest, nullptrImplicitlyConvertsToHandleParameter) {
    auto isValid = [](const OwnedDestroyableHandle& h) {
        return h.isValid();
    };
    ASSERT_FALSE(isValid(nullptr));
}

TEST(HandleTest, nullHandleCanBeAssignedValidHandleAndAdoptsItsCapability) {
    DestroyableImpl::resetDestroyCount();
    {
        OwnedDestroyableHandle handle(nullptr);
        handle = OwnedDestroyableHandle(new DestroyableImpl(), kTestCapability);
        ASSERT_TRUE(handle.isValid());
        ASSERT_EQUALS(handle->getCapabilityVersion(), kTestCapability);
        handle->assertValid();
    }
    ASSERT_EQUALS(DestroyableImpl::getDestroyCount(), 1);
}

DEATH_TEST(HandleTestDeathTest, ownedHandleAssertValid, "10596403") {
    OwnedDestroyableHandle handle(nullptr);
    handle->assertValid();
}

TEST(HandleTest, unownedHandleMoveAndDestroy) {
    DestroyableImpl::resetDestroyCount();
    {
        auto destroyableImplPtr = std::make_unique<DestroyableImpl>();

        UnownedDestroyableHandle handle(destroyableImplPtr.get(), kTestCapability);
        ASSERT_EQUALS(DestroyableImpl::getDestroyCount(), 0);
        handle->assertValid();
        {
            // Create invalid handle, which we will copy our valid handle into.
            UnownedDestroyableHandle targetHandle(nullptr);
            ASSERT_EQUALS(DestroyableImpl::getDestroyCount(), 0);
            ASSERT_FALSE(targetHandle.isValid());
            // Test copy assignment.
            targetHandle = handle;
            ASSERT_EQUALS(DestroyableImpl::getDestroyCount(), 0);

            ASSERT_TRUE(targetHandle.isValid());
            ASSERT_TRUE(handle.isValid());
            ASSERT_EQUALS(DestroyableImpl::getDestroyCount(), 0);
        }
        // targetHandle went out of scope, ensure we did not call destructor.
        ASSERT_EQUALS(DestroyableImpl::getDestroyCount(), 0);
        {
            // Copy constructor
            UnownedDestroyableHandle targetHandle(handle);
            ASSERT_EQUALS(DestroyableImpl::getDestroyCount(), 0);
            ASSERT_TRUE(targetHandle.isValid());
            ASSERT_TRUE(handle.isValid());
        }
        ASSERT_EQUALS(DestroyableImpl::getDestroyCount(), 0);

        {
            // Move constructor.
            UnownedDestroyableHandle targetHandle(std::move(handle));
            ASSERT_EQUALS(DestroyableImpl::getDestroyCount(), 0);
            ASSERT_TRUE(targetHandle.isValid());
            ASSERT_FALSE(handle.isValid());  // NOLINT(bugprone-use-after-move)
        }
        ASSERT_EQUALS(DestroyableImpl::getDestroyCount(), 0);
        handle = UnownedDestroyableHandle(destroyableImplPtr.get(), kTestCapability);
        ASSERT_TRUE(handle.isValid());

        {
            // Create invalid handle, which we will move our valid handle into.
            UnownedDestroyableHandle targetHandle(nullptr);
            ASSERT_EQUALS(DestroyableImpl::getDestroyCount(), 0);
            ASSERT_FALSE(targetHandle.isValid());
            // Test move assignment.
            targetHandle = std::move(handle);
            ASSERT_EQUALS(DestroyableImpl::getDestroyCount(), 0);

            ASSERT_TRUE(targetHandle.isValid());
            ASSERT_FALSE(handle.isValid());  // NOLINT(bugprone-use-after-move)
            ASSERT_EQUALS(DestroyableImpl::getDestroyCount(), 0);
        }
        ASSERT_EQUALS(DestroyableImpl::getDestroyCount(), 0);
        handle = UnownedDestroyableHandle(destroyableImplPtr.get(), kTestCapability);
        ASSERT_TRUE(handle.isValid());
        {
            // Create invalid handle, which we will move our valid handle into.
            UnownedDestroyableHandle targetHandle(nullptr);
            ASSERT_EQUALS(DestroyableImpl::getDestroyCount(), 0);
            ASSERT_FALSE(targetHandle.isValid());
            // Test copy assignment.
            targetHandle = handle;
            ASSERT_EQUALS(DestroyableImpl::getDestroyCount(), 0);

            ASSERT_TRUE(targetHandle.isValid());
            ASSERT_TRUE(handle.isValid());
            ASSERT_EQUALS(DestroyableImpl::getDestroyCount(), 0);
        }
    }
    // unique_ptr finally goes out of scope, calls destructor.
    ASSERT_EQUALS(DestroyableImpl::getDestroyCount(), 1);
}

DEATH_TEST(HandleTestDeathTest, ownedHandleConstructorRejectsNullVtable, "517") {
    DestroyableCAPI obj{nullptr};
    OwnedDestroyableHandle handle(&obj, kTestCapability);
}

DEATH_TEST(HandleTestDeathTest, unownedHandleConstructorRejectsNullVtable, "517") {
    DestroyableCAPI obj{nullptr};
    UnownedDestroyableHandle handle(&obj, kTestCapability);
}

DEATH_TEST(HandleTestDeathTest, ownedHandleConstructorRejectsNullDestroyPointer, "517") {
    DestroyableVTable invalidVtable{.destroy = nullptr};
    DestroyableCAPI obj{&invalidVtable};
    OwnedDestroyableHandle handle(&obj, kTestCapability);
}

DEATH_TEST(HandleTestDeathTest, handleConstructorRejectsCapabilityBelowMinSupported, "531") {
    DestroyableImpl impl;
    UnownedDestroyableHandle handle(&impl, CapabilityVersion::zeroCapability());
}

DEATH_TEST(HandleTestDeathTest, handleConstructorRejectsCapabilityAboveMaxSupported, "531") {
    DestroyableImpl impl;
    UnownedDestroyableHandle handle(&impl,
                                    CapabilityVersion(MONGODB_EXTENSION_API_MAJOR_VERSION + 1, 0));
}
}  // namespace
}  // namespace mongo::extension
