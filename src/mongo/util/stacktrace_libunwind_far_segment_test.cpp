// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/unittest/unittest.h"
#include "mongo/util/stacktrace_libunwind_far_segment_test_functions.h"
#include "mongo/util/stacktrace_libunwind_test_functions.h"

#include <cstdint>
#include <string>

#include <link.h>

#include <absl/debugging/symbolize.h>

#if defined(__s390__) || defined(__s390x__) || defined(__zarch__)
#define MONGO_S390 1
#endif

namespace mongo {
namespace {

// Describes the PT_LOAD segment of the main executable that contains an address.
struct LoadSegment {
    bool found = false;
    bool executable = false;
    uintptr_t start = 0;
    // `p_vaddr - p_offset`: how far the segment's addresses are from its file offsets.
    uintptr_t vaddrMinusOffset = 0;
};

LoadSegment findLoadSegmentInMainExecutable(uintptr_t addr) {
    struct Query {
        uintptr_t addr;
        LoadSegment result;
    } query{addr, {}};
    dl_iterate_phdr(
        [](dl_phdr_info* info, size_t, void* data) {
            auto& q = *static_cast<Query*>(data);
            for (size_t i = 0; i < info->dlpi_phnum; ++i) {
                const auto& ph = info->dlpi_phdr[i];
                if (ph.p_type != PT_LOAD)
                    continue;
                uintptr_t start = info->dlpi_addr + ph.p_vaddr;
                if (q.addr >= start && q.addr < start + ph.p_memsz) {
                    q.result = {true, (ph.p_flags & PF_X) != 0, start, ph.p_vaddr - ph.p_offset};
                }
            }
            // The main executable is always the first object visited, so stop after it.
            return 1;
        },
        &query);
    return query.result;
}

// A binary can have more than one executable segment, each with a different relationship between
// file offsets and addresses (llvm-bolt output does). `farSegmentFunction` is linked into such a
// segment. Checks that the linker really produced that layout, so that the tests relying on it
// cannot silently stop testing anything.
void assertFarSegmentFunctionIsInItsOwnSegment() {
    auto farSegment = findLoadSegmentInMainExecutable(
        reinterpret_cast<uintptr_t>(&unwind_test_detail::farSegmentFunction));
    auto mainSegment =
        findLoadSegmentInMainExecutable(reinterpret_cast<uintptr_t>(&unwind_test_detail::trace));
    ASSERT(farSegment.found);
    ASSERT(mainSegment.found);
    ASSERT(farSegment.executable);
    ASSERT(mainSegment.executable);
    ASSERT_NE(farSegment.start, mainSegment.start);
    ASSERT_NE(farSegment.vaddrMinusOffset, mainSegment.vaddrMinusOffset);
}

// On our current version of libunwind, unw_get_proc_name() is failing consistently on s390. This
// isn't a problem for our production stack traces, as falling back to dladdr() works. It does,
// however, break this libunwind-specific test.
#ifndef MONGO_S390
// libunwind names the frames of stack traces.
TEST(Unwind, SecondExecutableSegmentLibunwind) {
    assertFarSegmentFunctionIsInItsOwnSegment();
    std::string stacktrace;
    unwind_test_detail::farSegmentFunction(
        [](void* out) { *static_cast<std::string*>(out) = unwind_test_detail::trace(); },
        &stacktrace);
    ASSERT_STRING_CONTAINS(stacktrace, "farSegmentFunction");
}
#endif  // MONGO_S390

// abseil names the frames of heap profiler stacks.
TEST(Unwind, SecondExecutableSegmentAbseil) {
    assertFarSegmentFunctionIsInItsOwnSegment();
    char symbol[1024];
    ASSERT(absl::Symbolize(
        reinterpret_cast<void*>(&unwind_test_detail::farSegmentFunction), symbol, sizeof(symbol)));
    ASSERT_STRING_CONTAINS(std::string{symbol}, "farSegmentFunction");
}

}  // namespace
}  // namespace mongo
