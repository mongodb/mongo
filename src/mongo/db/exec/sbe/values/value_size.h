// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/exec/sbe/values/value.h"

namespace mongo::sbe::value {

size_t getApproximateSize(TypeTags tag, Value val);

}  // namespace mongo::sbe::value
