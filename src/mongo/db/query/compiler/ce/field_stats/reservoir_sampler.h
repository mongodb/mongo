// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/platform/random.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <utility>
#include <vector>

namespace mongo::ce {

/**
 * A uniform reservoir sample of up to 'k' items from a stream, based on Li's Algorithm L.
 */
template <class T>
class ReservoirSamplerL {
public:
    ReservoirSamplerL(size_t k, std::int64_t seed) : _k(k), _random(mixSeed(seed)) {}

    /**
     * Offers the next stream item; calls 'makeItem' only if the item is selected.
     */
    template <class MakeItem>
    void offer(MakeItem&& makeItem) {
        if (_k == 0) {
            return;
        }
        ++_seen;
        if (_reservoir.size() < _k) {
            _reservoir.push_back(makeItem());
            if (_reservoir.size() == _k) {
                _w = std::exp(logUniform() / static_cast<double>(_k));
                advance();
            }
            return;
        }
        if (_seen != _nextSelected) {
            return;
        }
        _reservoir[static_cast<size_t>(_random.nextInt64(static_cast<std::int64_t>(_k)))] =
            makeItem();
        _w *= std::exp(logUniform() / static_cast<double>(_k));
        advance();
    }

    /** Returns the number of items offered so far. */
    size_t seen() const {
        return _seen;
    }

    const std::vector<T>& sample() const {
        return _reservoir;
    }

    std::vector<T> takeSample() {
        return std::move(_reservoir);
    }

private:
    // Scrambles the seed (SplitMix64) so nearby seeds give uncorrelated streams.
    static std::int64_t mixSeed(std::int64_t seed) {
        auto z = static_cast<std::uint64_t>(seed) + 0x9E3779B97F4A7C15ULL;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        return static_cast<std::int64_t>(z ^ (z >> 31));
    }

    // Returns the log of a uniform random number in (0, 1].
    double logUniform() {
        return std::log(1.0 - _random.nextCanonicalDouble());
    }

    // Computes the stream position of the next item to select.
    void advance() {
        const double denominator = std::log1p(-_w);
        // -inf (w rounded to 1) means select the next item.
        const double skip = std::isinf(denominator) ? 0.0 : std::floor(logUniform() / denominator);
        constexpr double kMax = static_cast<double>(std::numeric_limits<std::uint64_t>::max()) / 2;
        _nextSelected = _seen + 1 + static_cast<size_t>(std::min(skip, kMax));
    }

    const size_t _k;
    PseudoRandom _random;
    std::vector<T> _reservoir;
    size_t _seen = 0;
    size_t _nextSelected = 0;
    double _w = 1.0;
};

}  // namespace mongo::ce
