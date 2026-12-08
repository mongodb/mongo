// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/util/ctype.h"
#include "mongo/util/str.h"

#include <algorithm>
#include <cctype>  // NOLINT
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include <benchmark/benchmark.h>

// Verify the performance of our string processing algorithms.
// This can include std::string_view, util/str utilities, etc.

namespace mongo {
namespace {

std::string makeString(size_t size) {
    std::string_view fill = "The quick brown fox jumped over the lazy dog. ";
    std::string s;
    while (s.size() < size) {
        size_t avail = size - s.size();
        std::string_view fillSub = fill.substr(0, std::min(avail, fill.size()));
        s.append(fillSub.begin(), fillSub.end());
    }
    return s;
}

class NulSearchFixture : public benchmark::Fixture {
public:
    static std::vector<std::vector<int64_t>> args() {
        return {{0, 1, 3, 7, 8, 15, 31, 64}};
    }

    void SetUp(benchmark::State& state) override {
        _buf = _make(state.range(0));
        _p = _buf.data();
        _n = _buf.size();
    }

    void run(benchmark::State& state, auto f) {
        for (auto _ : state) {
            benchmark::DoNotOptimize(_p);
            benchmark::DoNotOptimize(f(_p, _n));
        }
    }

private:
    /**
     * Returns a field-name-like buffer: `len` non-NUL bytes, a NUL, then trailing bytes (like a
     * BSON element body).
     */
    static std::string _make(size_t len) {
        std::string s(len, 'a');
        s.push_back('\0');
        s.append(64, '\x01');
        return s;
    }

    std::string _buf;
    const char* _p = nullptr;
    size_t _n = 0;
};

BENCHMARK_DEFINE_F(NulSearchFixture, InlineStrnlen)(benchmark::State& state) {
    run(state, [](const char* p, size_t n) { return str::inlineStrnlen(p, n); });
}

BENCHMARK_DEFINE_F(NulSearchFixture, StdFindNul)(benchmark::State& state) {
    run(state, [](const char* p, size_t n) { return std::find(p, p + n, '\0') - p; });
}

BENCHMARK_DEFINE_F(NulSearchFixture, LibcStrnlen)(benchmark::State& state) {
    run(state, [](const char* p, size_t n) { return strnlen(p, n); });
}

BENCHMARK_DEFINE_F(NulSearchFixture, Memchr)(benchmark::State& state) {
    run(state, [](const char* p, size_t n) { return static_cast<const char*>(memchr(p, 0, n)); });
}

BENCHMARK_REGISTER_F(NulSearchFixture, InlineStrnlen)->ArgsProduct(NulSearchFixture::args());
BENCHMARK_REGISTER_F(NulSearchFixture, StdFindNul)->ArgsProduct(NulSearchFixture::args());
BENCHMARK_REGISTER_F(NulSearchFixture, LibcStrnlen)->ArgsProduct(NulSearchFixture::args());
BENCHMARK_REGISTER_F(NulSearchFixture, Memchr)->ArgsProduct(NulSearchFixture::args());

void BM_StringDataEqualCaseInsensitive(benchmark::State& state) {
    std::uint64_t items = 0;
    std::string s1 = makeString(1000);
    std::string s2 = s1;
    std::string_view sd1 = s1;
    for (auto _ : state) {
        benchmark::DoNotOptimize(str::equalCaseInsensitive(sd1, s2));
        ++items;
    }
    state.SetItemsProcessed(items);
}
BENCHMARK(BM_StringDataEqualCaseInsensitive);

void BM_StdToLower(benchmark::State& state) {
    std::uint64_t items = 0;
    std::string s1 = makeString(1000);
    for (auto _ : state) {
        for (char& c : s1)
            benchmark::DoNotOptimize(c = std::tolower(c));
        ++items;
    }
    state.SetItemsProcessed(items);
}
BENCHMARK(BM_StdToLower);

void BM_MongoCtypeToLower(benchmark::State& state) {
    std::uint64_t items = 0;
    std::string s1 = makeString(1000);
    for (auto _ : state) {
        for (char& c : s1)
            benchmark::DoNotOptimize(c = ctype::toLower(c));
        ++items;
    }
    state.SetItemsProcessed(items);
}
BENCHMARK(BM_MongoCtypeToLower);

void BM_StdIsAlpha(benchmark::State& state) {
    std::uint64_t items = 0;
    std::string s1 = makeString(1000);
    for (auto _ : state) {
        for (char& c : s1)
            benchmark::DoNotOptimize(std::isalpha(c));
        ++items;
    }
    state.SetItemsProcessed(items);
}
BENCHMARK(BM_StdIsAlpha);

void BM_MongoCtypeIsAlpha(benchmark::State& state) {
    std::uint64_t items = 0;
    std::string s1 = makeString(1000);
    for (auto _ : state) {
        for (char& c : s1)
            benchmark::DoNotOptimize(ctype::isAlpha(c));
        ++items;
    }
    state.SetItemsProcessed(items);
}
BENCHMARK(BM_MongoCtypeIsAlpha);

}  // namespace
}  // namespace mongo
