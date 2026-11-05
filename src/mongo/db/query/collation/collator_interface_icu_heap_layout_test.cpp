/**
 *    Copyright (C) 2026-present MongoDB, Inc.
 *
 *    This program is free software: you can redistribute it and/or modify
 *    it under the terms of the Server Side Public License, version 1,
 *    as published by MongoDB, Inc.
 *
 *    This program is distributed in the hope that it will be useful,
 *    but WITHOUT ANY WARRANTY; without even the implied warranty of
 *    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *    Server Side Public License for more details.
 *
 *    You should have received a copy of the Server Side Public License
 *    along with this program. If not, see
 *    <http://www.mongodb.com/licensing/server-side-public-license>.
 *
 *    As a special exception, the copyright holders give permission to link the
 *    code of portions of this program with the OpenSSL library under certain
 *    conditions as described in each individual source file and distribute
 *    linked combinations including the program with the OpenSSL library. You
 *    must comply with the Server Side Public License in all respects for
 *    all of the code used other than as permitted herein. If you modify file(s)
 *    with this exception, you may extend this exception to your version of the
 *    file(s), but you are not obligated to do so. If you do not wish to do so,
 *    delete this exception statement from your version. If you delete this
 *    exception statement from all source files in the program, then also delete
 *    it in the license file.
 */

#include "mongo/base/init.h"
#include "mongo/db/query/collation/collator_interface_icu.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/hex.h"

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <utility>

#include <unicode/coll.h>
#include <unicode/locid.h>
#include <unicode/uclean.h>
#include <unicode/utypes.h>

namespace mongo {
namespace {

// Places every ICU allocation directly after the previous one and overwrites freed blocks, so a
// sort key that picks up bytes from a neighboring or freed buffer differs from the key computed
// with the system allocator. With the system allocator such keys only differ for rare heap layouts.
namespace adjacent_alloc {
constexpr size_t kArenaSize = 256 * 1024 * 1024;
char* arena = nullptr;
size_t cursor = 0;
bool bumpMode = false;
std::map<const void*, size_t>* sizes = nullptr;

bool inArena(const void* p) {
    // dealloc() and realloc() also see pointers from the system allocator. Built-in relational
    // comparison of pointers into unrelated allocations is unspecified; std::less is a total order.
    std::less<const void*> less;
    return arena && !less(p, arena) && less(p, arena + kArenaSize);
}

void* U_CALLCONV alloc(const void*, size_t size) {
    if (!bumpMode) {
        return ::malloc(size);
    }
    // Keep the alignment malloc() guarantees.
    constexpr size_t kAlign = alignof(std::max_align_t);
    size = (size + kAlign - 1) & ~(kAlign - 1);
    invariant(cursor + size <= kArenaSize);
    void* p = arena + cursor;
    cursor += size;
    (*sizes)[p] = size;
    return p;
}

void U_CALLCONV dealloc(const void*, void* p) {
    if (!inArena(p)) {
        ::free(p);
        return;
    }
    std::memset(p, 0xEE, (*sizes)[p]);
}

void* U_CALLCONV realloc(const void* ctx, void* p, size_t size) {
    if (p && !inArena(p)) {
        return ::realloc(p, size);
    }
    void* n = alloc(ctx, size);
    if (p) {
        std::memcpy(n, p, std::min(size, (*sizes)[p]));
        dealloc(ctx, p);
    }
    return n;
}

void install() {
    arena = static_cast<char*>(::malloc(kArenaSize));
    sizes = new std::map<const void*, size_t>();
    UErrorCode status = U_ZERO_ERROR;
    u_setMemoryFunctions(nullptr, alloc, realloc, dealloc, &status);
    invariant(U_SUCCESS(status));
}
}  // namespace adjacent_alloc

// u_setMemoryFunctions() must be called before ICU allocates anything, so install the hooks
// before ICU data is loaded. This is also why the test lives in its own binary.
MONGO_INITIALIZER_GENERAL(InstallAdjacentIcuAllocator, (), ("LoadICUData"))(InitializerContext*) {
    adjacent_alloc::install();
}

std::string keyOf(const CollatorInterfaceICU& collator, const std::string& s) {
    const auto key = collator.getComparisonKey(s);
    return std::string(key.getKeyData().rawData(), key.getKeyData().size());
}

TEST(CollatorInterfaceICUTest, ComparisonKeyDoesNotDependOnHeapLayout) {
    Collation collationSpec;
    collationSpec.setLocale("en");
    UErrorCode status = U_ZERO_ERROR;
    std::unique_ptr<icu::Collator> coll(icu::Collator::createInstance(icu::Locale("en"), status));
    ASSERT(U_SUCCESS(status));
    coll->setStrength(icu::Collator::TERTIARY);
    CollatorInterfaceICU icuCollator(collationSpec, std::move(coll));

    // Mixed case plus punctuation gives non-trivial primary, secondary and tertiary levels.
    const std::string alphabet =
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 .,-";
    std::mt19937 rng(132620);
    for (size_t len = 1; len <= 700; ++len) {
        for (int rep = 0; rep < 20; ++rep) {
            std::string s;
            for (size_t i = 0; i < len; ++i) {
                s.push_back(alphabet[rng() % alphabet.size()]);
            }
            adjacent_alloc::bumpMode = false;
            const std::string expected = keyOf(icuCollator, s);
            adjacent_alloc::bumpMode = true;
            const std::string actual = keyOf(icuCollator, s);
            adjacent_alloc::bumpMode = false;
            ASSERT_EQ(hexblob::encode(expected), hexblob::encode(actual))
                << "string length " << len << ": " << s;
        }
    }
}

}  // namespace
}  // namespace mongo
