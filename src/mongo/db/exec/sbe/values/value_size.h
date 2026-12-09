// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/exec/sbe/values/value.h"

#include <tuple>

namespace mongo::sbe::value {

int getApproximateSize(TypeTags tag, Value val);

/**
 * Like getApproximateSize(), but returns the two figures that memory tracking needs for a value,
 * as (full, unique).
 *
 * 'full' is the estimate: exactly what getApproximateSize() returns. A stage uses it to decide
 * when to spill, because allocation time charges are not attributed to a stage.
 *
 * 'unique' is the part of 'full' that was not already charged to the ambient memory charger when
 * the value was allocated. It is what still has to be charged at a checkpoint, so that no byte is
 * counted twice, and what a memory limit check should look at. Until a type is charged at
 * allocation, its 'unique' equals its 'full'.
 *
 * Containers add up the figures of their elements.
 */
std::tuple<size_t, size_t> getApproximateSizeFigures(TypeTags tag, Value val);

}  // namespace mongo::sbe::value
