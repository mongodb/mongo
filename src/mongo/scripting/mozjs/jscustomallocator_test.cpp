// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/config.h"  // IWYU pragma: keep
#include "mongo/scripting/engine.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/scopeguard.h"

#include <memory>
#include <string>
#include <string_view>

#include <jscustomallocator.h>

#include "mozilla/RefPtr.h"
#include "mozilla/StringBuffer.h"
#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>
#include <fmt/format.h>

namespace mongo {
namespace mozjs {


class JSCustomAllocatorTest : public unittest::Test {
protected:
    void setUp() override {
        mongo::sm::reset(0, false);

        // Note: get_total_bytes() is an estimate and won't exactly count allocated bytes,
        // test should only compare to 0
        ASSERT_EQUALS(mongo::sm::get_total_bytes(), 0);
    }

    void tearDown() override {
        mongo::sm::reset(0, false);
    }
};


TEST_F(JSCustomAllocatorTest, MallocUpToLimit) {
    mongo::sm::reset(100, false);
    ASSERT_EQUALS(mongo::sm::get_total_bytes(), 0);

    void* ptr1 = js_malloc(20);
    ASSERT_NOT_EQUALS(ptr1, nullptr);
    ASSERT_GREATER_THAN(mongo::sm::get_total_bytes(), 0);

    void* ptr2 = js_malloc(60);
    ASSERT_NOT_EQUALS(ptr2, nullptr);

    ASSERT_EQUALS(js_malloc(50), nullptr);

    js_free(ptr2);
    ptr2 = nullptr;

    void* ptr3 = js_malloc(50);
    ASSERT_NOT_EQUALS(ptr3, nullptr);

    js_free(ptr1);
    js_free(ptr3);
    ASSERT_EQUALS(mongo::sm::get_total_bytes(), 0);
}

TEST_F(JSCustomAllocatorTest, ReallocUpToLimit) {
    mongo::sm::reset(100, false);
    ASSERT_EQUALS(mongo::sm::get_total_bytes(), 0);

    void* ptr1 = js_malloc(20);
    ASSERT_NOT_EQUALS(ptr1, nullptr);
    ASSERT_GREATER_THAN(mongo::sm::get_total_bytes(), 0);

    void* ptr2 = js_realloc(ptr1, 40);
    ASSERT_NOT_EQUALS(ptr2, nullptr);

    void* ptr3 = js_realloc(ptr2, 200);
    ASSERT_EQUALS(ptr3, nullptr);

    js_free(ptr2);
    ASSERT_EQUALS(mongo::sm::get_total_bytes(), 0);
}


TEST_F(JSCustomAllocatorTest, CallocUpToLimit) {
    mongo::sm::reset(100, false);
    ASSERT_EQUALS(mongo::sm::get_total_bytes(), 0);

    void* ptr1 = js_calloc(10, 2);
    ASSERT_NOT_EQUALS(ptr1, nullptr);
    ASSERT_GREATER_THAN(mongo::sm::get_total_bytes(), 0);

    void* ptr2 = js_calloc(10, 6);
    ASSERT_NOT_EQUALS(ptr2, nullptr);

    ASSERT_EQUALS(js_calloc(50), nullptr);

    js_free(ptr2);
    ptr2 = nullptr;

    void* ptr3 = js_calloc(50);
    ASSERT_NOT_EQUALS(ptr3, nullptr);

    js_free(ptr1);
    js_free(ptr3);
    ASSERT_EQUALS(mongo::sm::get_total_bytes(), 0);
}


// control for whether allocations are happening in a query or just during setup/teardown
TEST_F(JSCustomAllocatorTest, SetupScriptEngine) {
    mongo::ScriptEngine::setup(ExecutionEnvironment::TestRunner);
    std::unique_ptr<mongo::Scope> scope(mongo::getGlobalScriptEngine()->newScope());
    scope.reset();
    setGlobalScriptEngine(nullptr);
}

// SERVER-113893 trigger js_arena_malloc and verify that entire buffer is valid
TEST_F(JSCustomAllocatorTest, SingleAlloc) {
    mongo::ScriptEngine::setup(ExecutionEnvironment::TestRunner);
    std::unique_ptr<mongo::Scope> scope(mongo::getGlobalScriptEngine()->newScope());

    std::string codeStr = R"(
            const buf = new ArrayBuffer(128);
            const view = new Uint8Array(buf);
            for (let i = 0; i < 128; i++) view[i] = i;
        )";
    std::string_view code(codeStr);

    ASSERT_DOES_NOT_THROW(scope->exec(code,
                                      "root_module",
                                      true /* printResult */,
                                      true /* reportError */,
                                      true /* assertOnError , timeout*/));
    scope.reset();
    setGlobalScriptEngine(nullptr);
}

TEST_F(JSCustomAllocatorTest, ResizeMany) {
    mongo::ScriptEngine::setup(ExecutionEnvironment::TestRunner);
    std::unique_ptr<mongo::Scope> scope(mongo::getGlobalScriptEngine()->newScope());

    std::string codeStr = R"(
            let buffers = [];
            const numBuffers = 100;
            for (let i = 0; i < numBuffers; i++) {
                const bufferSize = i * i;

                const buf = new ArrayBuffer(bufferSize);
                buffers.push(buf);

                // access entire buffer to make sure memory is valid
                const view = new Uint8Array(buf);
                for (let j = 0; j < bufferSize; j++) {
                    view[j] = j;
                }
            }

            // resize in reverse order so half get bigger and half get smaller
            for (let i = numBuffers - 1; i <= 0; i--) {
                const bufferSize = (numBuffers - i) * (numBuffers - i) + 3;

                buffers[i].resize(bufferSize);

                // access entire buffer to make sure memory is valid
                const view = new Uint8Array(buf);
                for (let j = 0; j < bufferSize; j++) {
                    view[j] = j;
                }
            }
        )";
    std::string_view code(codeStr);

    ASSERT_DOES_NOT_THROW(scope->exec(code,
                                      "root_module",
                                      true /* printResult */,
                                      true /* reportError */,
                                      true /* assertOnError , timeout*/));
    scope.reset();
    setGlobalScriptEngine(nullptr);
}

#ifdef MONGO_CONFIG_DEBUG_BUILD
// Sweep an OOM injection point across scope construction and assert that
// every failure surfaces as a DBException rather than crashing the process.
TEST_F(JSCustomAllocatorTest, OOMDuringScopeInitDoesNotCrash) {
    constexpr int64_t kDisableOomInjection = -1;

    mongo::ScriptEngine::setup(ExecutionEnvironment::TestRunner);
    ON_BLOCK_EXIT([] {
        mongo::sm::set_fail_on_allocation(kDisableOomInjection);
        setGlobalScriptEngine(nullptr);
    });

    // Chosen to comfortably exceed the allocations a full scope construction
    // performs on current SpiderMonkey; beyond this the hook never fires.
    constexpr int64_t kMaxScopeAllocationsWithMargin = 3800;
    // Step by 5 to keep the test's runtime tolerable. Set kStep to 1 when
    // upgrading SpiderMonkey so every allocation index is exercised — a new
    // crash site could hide at any single-allocation offset.
    constexpr int64_t kStep = 5;
    for (int64_t n = 0; n <= kMaxScopeAllocationsWithMargin; n += kStep) {
        mongo::sm::set_fail_on_allocation(n);
        try {
            std::unique_ptr<mongo::Scope> scope(
                mongo::getGlobalScriptEngine()->newScopeForCurrentThread());
            // Disarm so teardown allocations aren't hijacked.
            mongo::sm::set_fail_on_allocation(kDisableOomInjection);
            scope.reset();
        } catch (const DBException&) {
            mongo::sm::set_fail_on_allocation(kDisableOomInjection);
        }
    }
}
#endif  // MONGO_CONFIG_DEBUG_BUILD

// With tracking disabled, record_mmap_alloc should be a no-op.
TEST_F(JSCustomAllocatorTest, MmapTrackingDisabledByDefault) {
    mongo::sm::reset(0, false);
    mongo::sm::record_mmap_alloc(1024);
    ASSERT_EQUALS(mongo::sm::get_mmap_bytes(), 0);
    ASSERT_EQUALS(mongo::sm::get_total_bytes(), 0);
}

// Basic alloc/free round-trip with mmap tracking enabled.
TEST_F(JSCustomAllocatorTest, MmapAllocAndFree) {
    // A non-zero limit is required; record_mmap_alloc no-ops when max_bytes == 0.
    mongo::sm::reset(10 * 1024 * 1024, true);
    mongo::sm::record_mmap_alloc(1024 * 1024);
    ASSERT_EQUALS(mongo::sm::get_mmap_bytes(), 1024 * 1024);
    ASSERT_EQUALS(mongo::sm::get_total_bytes(), 1024 * 1024);

    mongo::sm::record_mmap_free(1024 * 1024);
    ASSERT_EQUALS(mongo::sm::get_mmap_bytes(), 0);
    ASSERT_EQUALS(mongo::sm::get_total_bytes(), 0);
}

// mmap bytes count towards the shared total and can trigger OOM (signal_oom is
// a safe no-op in unit-test context where no JSContext is running).
TEST_F(JSCustomAllocatorTest, MmapCountedTowardsLimit) {
    constexpr size_t kLimit = 2 * 1024 * 1024;  // 2 MB
    mongo::sm::reset(kLimit, true);

    // A malloc allocation of 0.5 MB should succeed and register in the total.
    void* ptr = js_malloc(512 * 1024);
    ASSERT_NOT_EQUALS(ptr, nullptr);

    // First mmap alloc (1 MB): total is now ~1.5 MB, still under the 2 MB limit.
    mongo::sm::record_mmap_alloc(1024 * 1024);
    ASSERT_GREATER_THAN_OR_EQUALS(mongo::sm::get_total_bytes(), (1024 * 1024) + (512 * 1024));

    // Second mmap alloc (1 MB): pushes total over 2 MB limit.  signal_oom() is
    // called internally but is a safe no-op here; the counter still increments.
    mongo::sm::record_mmap_alloc(1024 * 1024);
    ASSERT_GREATER_THAN(mongo::sm::get_total_bytes(), kLimit);

    // Clean up.
    mongo::sm::record_mmap_free(2 * 1024 * 1024);
    js_free(ptr);
    ASSERT_EQUALS(mongo::sm::get_mmap_bytes(), 0);
    ASSERT_EQUALS(mongo::sm::get_total_bytes(), 0);
}

// malloc_bytes and mmap_bytes are tracked independently; get_total_bytes() is
// their sum.
TEST_F(JSCustomAllocatorTest, MmapAndMallocIndependent) {
    mongo::sm::reset(10 * 1024 * 1024, true);

    void* ptr = js_malloc(64 * 1024);
    ASSERT_NOT_EQUALS(ptr, nullptr);
    ASSERT_GREATER_THAN(mongo::sm::get_malloc_bytes(), 0);
    ASSERT_EQUALS(mongo::sm::get_mmap_bytes(), 0);

    mongo::sm::record_mmap_alloc(128 * 1024);
    ASSERT_EQUALS(mongo::sm::get_mmap_bytes(), 128 * 1024);
    ASSERT_EQUALS(mongo::sm::get_total_bytes(),
                  mongo::sm::get_malloc_bytes() + mongo::sm::get_mmap_bytes());

    mongo::sm::record_mmap_free(128 * 1024);
    js_free(ptr);
    ASSERT_EQUALS(mongo::sm::get_malloc_bytes(), 0);
    ASSERT_EQUALS(mongo::sm::get_mmap_bytes(), 0);
    ASSERT_EQUALS(mongo::sm::get_total_bytes(), 0);
}

// Toggling mmap tracking off via reset() suppresses subsequent record_mmap_alloc calls.
TEST_F(JSCustomAllocatorTest, MmapTrackingToggle) {
    // Enable tracking with a non-zero limit so record_mmap_alloc actually counts.
    mongo::sm::reset(10 * 1024 * 1024, true);
    mongo::sm::record_mmap_alloc(1024);
    ASSERT_EQUALS(mongo::sm::get_mmap_bytes(), 1024);

    // Free before reset — reset() asserts mmap_bytes == 0 as a production invariant
    // (it is only called when a new JS runtime is created, at which point all prior
    // allocations must already have been freed by the shutdown GC).
    mongo::sm::record_mmap_free(1024);
    ASSERT_EQUALS(mongo::sm::get_mmap_bytes(), 0);

    // Toggle tracking off; subsequent alloc calls should be ignored.
    mongo::sm::reset(0, false);
    mongo::sm::record_mmap_alloc(2048);
    ASSERT_EQUALS(mongo::sm::get_mmap_bytes(), 0);
}

// Allocating a StringBuffer from a JS arena counts against malloc_bytes; releasing it returns the
// counter to zero.
TEST_F(JSCustomAllocatorTest, StringBufferArenaAllocIsBalancedOnRelease) {
    mongo::sm::reset(10 * 1024 * 1024, true);

    {
        RefPtr<mozilla::StringBuffer> buffer =
            mozilla::StringBuffer::Alloc(1024, mozilla::Some(js::StringBufferArena));
        ASSERT_TRUE(buffer);
        ASSERT_GREATER_THAN(mongo::sm::get_malloc_bytes(), 0);
    }

    ASSERT_EQUALS(mongo::sm::get_malloc_bytes(), 0);
    ASSERT_EQUALS(mongo::sm::get_total_bytes(), 0);
}

// Reallocating an arena-backed StringBuffer and releasing it returns the counter to zero.
TEST_F(JSCustomAllocatorTest, StringBufferArenaReallocIsBalancedOnRelease) {
    mongo::sm::reset(10 * 1024 * 1024, true);

    mozilla::StringBuffer* buffer =
        mozilla::StringBuffer::Alloc(1024, mozilla::Some(js::StringBufferArena)).take();
    ASSERT_TRUE(buffer);

    buffer = mozilla::StringBuffer::Realloc(buffer, 4096, mozilla::Some(js::StringBufferArena));
    ASSERT_TRUE(buffer);

    buffer->Release();

    ASSERT_EQUALS(mongo::sm::get_malloc_bytes(), 0);
    ASSERT_EQUALS(mongo::sm::get_total_bytes(), 0);
}

// A StringBuffer allocated without an arena uses plain malloc and is not counted; releasing it
// leaves the counter at zero.
TEST_F(JSCustomAllocatorTest, StringBufferPlainAllocIsBalancedOnRelease) {
    mongo::sm::reset(10 * 1024 * 1024, true);

    {
        RefPtr<mozilla::StringBuffer> buffer = mozilla::StringBuffer::Alloc(1024);
        ASSERT_TRUE(buffer);
        ASSERT_EQUALS(mongo::sm::get_malloc_bytes(), 0);
    }

    ASSERT_EQUALS(mongo::sm::get_malloc_bytes(), 0);
    ASSERT_EQUALS(mongo::sm::get_total_bytes(), 0);
}

// Reallocating a plain-malloc StringBuffer with plain realloc and releasing it leaves the counter
// at zero.
TEST_F(JSCustomAllocatorTest, StringBufferPlainReallocIsBalancedOnRelease) {
    mongo::sm::reset(10 * 1024 * 1024, true);

    mozilla::StringBuffer* buffer = mozilla::StringBuffer::Alloc(1024).take();
    ASSERT_TRUE(buffer);

    buffer = mozilla::StringBuffer::Realloc(buffer, 4096, mozilla::Nothing());
    ASSERT_TRUE(buffer);

    buffer->Release();

    ASSERT_EQUALS(mongo::sm::get_malloc_bytes(), 0);
    ASSERT_EQUALS(mongo::sm::get_total_bytes(), 0);
}

}  // namespace mozjs
}  // namespace mongo
