// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0
#include "mongo/db/extension/shared/c_api_adapter.h"

#include "mongo/db/extension/shared/per_version_adapter.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/unittest.h"

#include <cstdint>

namespace mongo::extension {
namespace {

// A stand-in for a public/api.h type: a C struct whose first field is its vtable pointer, followed
// by an extra field so the forwarding constructor can be exercised.
struct TestCApiVTable {
    uint32_t (*get_extra)(const struct TestCApi* self);
};

struct TestCApi {
    const TestCApiVTable* vtable;
    uint32_t extra;
};

constexpr CapabilityVersion kV10 = CapabilityVersion(1, 0);
constexpr CapabilityVersion kV11 = CapabilityVersion(1, 1);

class TestCapabilityAdapter final : public CapabilityAdapter<TestCapabilityAdapter, TestCApi> {
public:
    MONGO_EXTENSION_ADAPTER_ACTIVE_BASELINE_CAPABILITY_BOUNDS();

    TestCapabilityAdapter(const CapabilityVersion& capability, uint32_t extra)
        : CapabilityAdapter(capability, &VTABLE, extra) {}

    static const CapabilityVersion& capabilityOf(const TestCApi* self) {
        return _capabilityOf(self);
    }

private:
    static uint32_t _getExtra(const TestCApi* self) {
        return self->extra;
    }

    static constexpr TestCApiVTable VTABLE = {.get_extra = &_getExtra};
};

// Introduced in 1.1, so 1.0 is below its range.
class TestV11CapabilityAdapter final
    : public CapabilityAdapter<TestV11CapabilityAdapter, TestCApi> {
public:
    MONGO_EXTENSION_ADAPTER_ACTIVE_CAPABILITY_BOUNDS(kV11);

    explicit TestV11CapabilityAdapter(const CapabilityVersion& capability)
        : CapabilityAdapter(capability, &VTABLE, 0u) {}

private:
    static constexpr TestCApiVTable VTABLE = {.get_extra = nullptr};
};

// Introduced in 1.1, vended per negotiated version.
template <uint32_t kPacked>
class TestPerVersionAdapter final
    : public PerVersionAdapter<TestPerVersionAdapter<kPacked>, TestCApi, kPacked> {
    using Base = PerVersionAdapter<TestPerVersionAdapter<kPacked>, TestCApi, kPacked>;

public:
    MONGO_EXTENSION_ADAPTER_ACTIVE_CAPABILITY_BOUNDS(kV11);
    using Base::kCapability;

private:
    // Qualified, or it would befriend an unrelated template in this anonymous namespace.
    template <template <uint32_t> class InstanceT, typename CApiT>
    friend CApiT* mongo::extension::getNegotiatedVersionInstance(const CapabilityVersion&);

    TestPerVersionAdapter() : Base(&VTABLE, kPacked) {}

    static TestCApi* getInstancePtr() {
        static TestPerVersionAdapter sInstance;
        return &sInstance;
    }

    static uint32_t _getExtra(const TestCApi* self) {
        return self->extra;
    }

    static constexpr TestCApiVTable VTABLE = {.get_extra = &_getExtra};
};

// Retired after 1.0, so every later version, latest included, is above its range.
template <uint32_t kPacked>
class TestRetiredPerVersionAdapter final
    : public PerVersionAdapter<TestRetiredPerVersionAdapter<kPacked>, TestCApi, kPacked> {
    using Base = PerVersionAdapter<TestRetiredPerVersionAdapter<kPacked>, TestCApi, kPacked>;

public:
    MONGO_EXTENSION_ADAPTER_CAPABILITY_BOUNDS(kV10, kV10);

private:
    template <template <uint32_t> class InstanceT, typename CApiT>
    friend CApiT* mongo::extension::getNegotiatedVersionInstance(const CapabilityVersion&);

    TestRetiredPerVersionAdapter() : Base(&VTABLE, kPacked) {}

    static TestCApi* getInstancePtr() {
        static TestRetiredPerVersionAdapter sInstance;
        return &sInstance;
    }

    static constexpr TestCApiVTable VTABLE = {.get_extra = nullptr};
};

// Only the MONGO_EXTENSION_ADAPTER_*_CAPABILITY_BOUNDS macros satisfy the bounds requirement; a
// hand-written declaration with the same value is rejected.
struct HandWrittenBounds {
    static constexpr CapabilityBounds kCapabilityBounds = CapabilityBounds::activeBaseline();
};
struct MacroBounds {
    MONGO_EXTENSION_ADAPTER_ACTIVE_BASELINE_CAPABILITY_BOUNDS();
};
struct MacroRetiredBounds {
    MONGO_EXTENSION_ADAPTER_CAPABILITY_BOUNDS(kV10, kV10);
};
static_assert(!DeclaresCapabilityBounds<HandWrittenBounds>);
static_assert(DeclaresCapabilityBounds<MacroBounds>);
static_assert(MacroBounds::kCapabilityBounds == CapabilityBounds::activeBaseline());
static_assert(MacroRetiredBounds::kCapabilityBounds == CapabilityBounds(kV10, kV10));
static_assert(TestV11CapabilityAdapter::kCapabilityBounds ==
              CapabilityBounds(kV11, CapabilityVersion::latestCapability()));
static_assert(TestPerVersionAdapter<static_cast<uint32_t>(kV11)>::kCapability == kV11);
static_assert(CapabilityVersion::latestCapability() > kV10);

TEST(CApiAdapterTest, ForwardsVTableAndExtraFields) {
    TestCapabilityAdapter adapter(kV10, 42);
    const TestCApi* asCApi = &adapter;
    ASSERT_EQ(asCApi->vtable->get_extra(asCApi), 42u);
    ASSERT_EQ(asCApi->extra, 42u);
}

TEST(CApiAdapterTest, CApiSubobjectIsAtOffsetZero) {
    TestCapabilityAdapter adapter(kV10, 0);
    ASSERT_EQ(static_cast<const void*>(static_cast<const TestCApi*>(&adapter)),
              static_cast<const void*>(&adapter));
}

TEST(CApiAdapterTest, StoresAndRecoversCapability) {
    TestCapabilityAdapter adapter(kV11, 0);
    ASSERT_EQ(adapter.getCapabilityVersion(), kV11);
    ASSERT_EQ(TestCapabilityAdapter::capabilityOf(&adapter), kV11);
}

TEST(CApiAdapterTest, AcceptsEveryVersionInsideItsBounds) {
    ASSERT_EQ(TestV11CapabilityAdapter(kV11).getCapabilityVersion(), kV11);
    ASSERT_EQ(
        TestV11CapabilityAdapter(CapabilityVersion::latestCapability()).getCapabilityVersion(),
        CapabilityVersion::latestCapability());
}

DEATH_TEST(CApiAdapterTestDeathTest, RejectsCapabilityBelowMin, "14178101") {
    TestV11CapabilityAdapter adapter(kV10);
}

DEATH_TEST(CApiAdapterTestDeathTest, RejectsCapabilityAboveMax, "14178101") {
    TestCapabilityAdapter adapter(CapabilityVersion(MONGODB_EXTENSION_API_MAJOR_VERSION,
                                                    MONGODB_EXTENSION_API_MINOR_VERSION + 1),
                                  0);
}

DEATH_TEST(CApiAdapterTestDeathTest, RejectsZeroCapability, "14178101") {
    TestCapabilityAdapter adapter(CapabilityVersion::zeroCapability(), 0);
}

TEST(PerVersionAdapterTest, VendsInstancesInsideBounds) {
    TestCApi* instance = getNegotiatedVersionInstance<TestPerVersionAdapter, TestCApi>(kV11);
    ASSERT(instance != nullptr);
    // Each instance stores its own packed version in 'extra'.
    ASSERT_EQ(instance->vtable->get_extra(instance), static_cast<uint32_t>(kV11));
}

DEATH_TEST(PerVersionAdapterTestDeathTest, RejectsLookupBelowBounds, "14178100") {
    getNegotiatedVersionInstance<TestPerVersionAdapter, TestCApi>(kV10);
}

DEATH_TEST(PerVersionAdapterTestDeathTest, RejectsLookupAboveBounds, "14178100") {
    getNegotiatedVersionInstance<TestRetiredPerVersionAdapter, TestCApi>(
        CapabilityVersion::latestCapability());
}

}  // namespace
}  // namespace mongo::extension
