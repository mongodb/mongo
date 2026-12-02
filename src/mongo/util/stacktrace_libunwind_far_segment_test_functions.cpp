// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/util/stacktrace_libunwind_far_segment_test_functions.h"

#include "mongo/platform/compiler.h"

#define PREVENT_TAIL_CALL asm volatile("")  // NOLINT

namespace mongo::unwind_test_detail {

MONGO_COMPILER_NOINLINE __attribute__((section(".text_mongo_far_segment"))) void farSegmentFunction(
    void (*f)(void*), void* arg) {
    f(arg);
    PREVENT_TAIL_CALL;
}

}  // namespace mongo::unwind_test_detail
