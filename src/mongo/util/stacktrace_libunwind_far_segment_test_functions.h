// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

/**
 * This header and its source file define a function that is linked into a separate executable
 * segment, see stacktrace_libunwind_far_segment_test.cpp.
 */

namespace mongo::unwind_test_detail {

// Calls `f(arg)`. This function lives in a separate executable segment from the rest of the
// program's code, see stacktrace_libunwind_test_far_segment.ld.
void farSegmentFunction(void (*f)(void*), void* arg);

}  // namespace mongo::unwind_test_detail
