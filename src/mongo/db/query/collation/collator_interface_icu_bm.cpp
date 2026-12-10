// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/collation/collator_interface_icu.h"

#include "mongo/util/assert_util.h"

#include <memory>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include <benchmark/benchmark.h>
#include <unicode/coll.h>
#include <unicode/locid.h>
#include <unicode/utypes.h>

namespace mongo {
namespace {

std::unique_ptr<CollatorInterfaceICU> makeEnglishCollator() {
    Collation collationSpec;
    collationSpec.setLocale("en");
    UErrorCode status = U_ZERO_ERROR;
    std::unique_ptr<icu::Collator> coll(icu::Collator::createInstance(icu::Locale("en"), status));
    invariant(U_SUCCESS(status));
    coll->setStrength(icu::Collator::TERTIARY);
    return std::make_unique<CollatorInterfaceICU>(collationSpec, std::move(coll));
}

// Builds 'count' strings of 'numChars' characters each, drawn from 'alphabet'. Each alphabet entry
// is one UTF-8 encoded character.
std::vector<std::string> makeStrings(const std::vector<std::string>& alphabet,
                                     size_t numChars,
                                     size_t count) {
    std::mt19937 rng(132620);
    std::vector<std::string> strings(count);
    for (auto& s : strings) {
        for (size_t i = 0; i < numChars; ++i) {
            s += alphabet[rng() % alphabet.size()];
        }
    }
    return strings;
}

std::vector<std::string> asciiAlphabet() {
    std::vector<std::string> alphabet;
    for (char c :
         std::string("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 .,-")) {
        alphabet.emplace_back(1, c);
    }
    return alphabet;
}

std::vector<std::string> accentedAlphabet() {
    // e, e-acute, E-acute, u, u-umlaut, n-tilde, c-cedilla, a-grave.
    return {"e", "\xC3\xA9", "\xC3\x89", "u", "\xC3\xBC", "\xC3\xB1", "\xC3\xA7", "\xC3\xA0"};
}

void runComparisonKeyBenchmark(benchmark::State& state, const std::vector<std::string>& alphabet) {
    const auto collator = makeEnglishCollator();
    const auto strings = makeStrings(alphabet, state.range(0), 64);
    size_t i = 0;
    size_t keyBytes = 0;
    for (auto _ : state) {
        auto key = collator->getComparisonKey(strings[i++ % strings.size()]);
        keyBytes += key.getKeyData().size();
        benchmark::DoNotOptimize(key);
    }
    state.counters["avgKeyBytes"] =
        benchmark::Counter(static_cast<double>(keyBytes) / state.iterations());
}

void BM_ComparisonKeyAscii(benchmark::State& state) {
    runComparisonKeyBenchmark(state, asciiAlphabet());
}

void BM_ComparisonKeyAccented(benchmark::State& state) {
    runComparisonKeyBenchmark(state, accentedAlphabet());
}

// String lengths in characters. Keys of the longer strings exceed the 32-byte buffer inside
// icu::CollationKey, so they also measure ICU's heap reallocation of the key.
BENCHMARK(BM_ComparisonKeyAscii)
    ->Arg(8)
    ->Arg(32)
    ->Arg(64)
    ->Arg(128)
    ->Arg(256)
    ->Arg(384)
    ->Arg(512)
    ->Arg(1024);
BENCHMARK(BM_ComparisonKeyAccented)
    ->Arg(8)
    ->Arg(32)
    ->Arg(64)
    ->Arg(128)
    ->Arg(256)
    ->Arg(384)
    ->Arg(512)
    ->Arg(1024);

}  // namespace
}  // namespace mongo
