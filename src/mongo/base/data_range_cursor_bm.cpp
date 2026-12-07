// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/base/data_range_cursor.h"

#include <cstdint>
#include <numeric>
#include <vector>

#include <benchmark/benchmark.h>

namespace mongo {
namespace {

constexpr size_t kBufferSize = 1 << 20;

template <typename Cursor, bool NoThrow>
void BM_AdvanceWalk(benchmark::State& state) {
    std::vector<uint8_t> buffer(kBufferSize);
    std::iota(buffer.begin(), buffer.end(), 0);
    benchmark::ClobberMemory();

    for (auto _ : state) {
        Cursor cursor(buffer.data(), buffer.data() + buffer.size());
        uint8_t sum = 0;
        for (size_t i = 0; i < buffer.size() - 1;) {
            sum += *cursor.template data<uint8_t>();

            // Advance by a data-dependent amount to measure something similar to what actual
            // callers do
            auto advance = 1 + (sum & 1);
            i += advance;
            if constexpr (NoThrow) {
                cursor.advanceNoThrow(advance).ignore();
            } else {
                cursor.advance(advance);
            }
        }
        benchmark::DoNotOptimize(cursor);
        benchmark::DoNotOptimize(sum);
    }
    state.SetBytesProcessed(state.iterations() * buffer.size());
}

void BM_ConstDataRangeCursorAdvance(benchmark::State& state) {
    BM_AdvanceWalk<ConstDataRangeCursor, false>(state);
}

void BM_DataRangeCursorAdvance(benchmark::State& state) {
    BM_AdvanceWalk<DataRangeCursor, false>(state);
}

void BM_ConstDataRangeCursorAdvanceNoThrow(benchmark::State& state) {
    BM_AdvanceWalk<ConstDataRangeCursor, true>(state);
}

void BM_DataRangeCursorAdvanceNoThrow(benchmark::State& state) {
    BM_AdvanceWalk<DataRangeCursor, true>(state);
}

BENCHMARK(BM_ConstDataRangeCursorAdvance);
BENCHMARK(BM_DataRangeCursorAdvance);
BENCHMARK(BM_ConstDataRangeCursorAdvanceNoThrow);
BENCHMARK(BM_DataRangeCursorAdvanceNoThrow);

}  // namespace
}  // namespace mongo
