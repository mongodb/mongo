// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

/**
 * This source file and its header are for testing that static, hidden, etc.
 * functions appear in backtraces, see unwind_test.cpp.
 */

#include "mongo/util/stacktrace_libunwind_test_functions.h"

#include "mongo/platform/compiler.h"
#include "mongo/util/stacktrace.h"

#include <cstdlib>
#include <string>

#include <cxxabi.h>
#include <libunwind.h>  // IWYU pragma: keep

#include <fmt/format.h>

// IWYU pragma: no_include "libunwind-x86_64.h"

#define PREVENT_TAIL_CALL asm volatile("")  // NOLINT

// "static" means internal linkage only for functions at namespace scope.
MONGO_COMPILER_NOINLINE static void staticFunction(std::ostream& s) {
    mongo::printStackTrace(s);
    PREVENT_TAIL_CALL;
}

namespace {
MONGO_COMPILER_NOINLINE void anonymousNamespaceFunction(std::ostream& s) {
    staticFunction(s);
    PREVENT_TAIL_CALL;
}
}  // namespace

MONGO_COMPILER_NOINLINE MONGO_COMPILER_API_HIDDEN_FUNCTION void hiddenFunction(std::ostream& s) {
    anonymousNamespaceFunction(s);
    PREVENT_TAIL_CALL;
}

namespace mongo {

namespace unwind_test_detail {
MONGO_COMPILER_NOINLINE void normalFunction(std::ostream& s) {
    hiddenFunction(s);
    PREVENT_TAIL_CALL;
}

std::string trace() {
    std::string out;
    unw_cursor_t cursor;
    unw_context_t context;

    // Initialize cursor to current frame for local unwinding.
    unw_getcontext(&context);
    unw_init_local(&cursor, &context);
    // Unwind frames one by one, going up the frame stack.
    while (unw_step(&cursor) > 0) {
        unw_word_t offset, pc;
        unw_get_reg(&cursor, UNW_REG_IP, &pc);
        if (pc == 0) {
            break;
        }
        out += fmt::format("0x{:x}:", pc);
        char sym[32 << 10];
        char* name = sym;
        int err;
        if ((err = unw_get_proc_name(&cursor, sym, sizeof(sym), &offset)) != 0) {
            out +=
                fmt::format(" -- error: unable to obtain symbol name for this frame: {:d}\n", err);
            continue;
        }
        name = sym;
        int status;
        char* demangled_name;
        if ((demangled_name = abi::__cxa_demangle(sym, nullptr, nullptr, &status))) {
            name = demangled_name;
        }
        out += fmt::format(" ({:s}+0x{:x})\n", name, offset);
        if (name != sym) {
            free(name);  // allocated by abi::__cxa_demangle
        }
    }
    return out;
}
}  // namespace unwind_test_detail
}  // namespace mongo
