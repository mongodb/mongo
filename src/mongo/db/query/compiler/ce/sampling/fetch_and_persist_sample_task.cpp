// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/ce/sampling/fetch_and_persist_sample_task.h"

#include <utility>

namespace mongo::ce {

FetchAndPersistSampleTask::FetchAndPersistSampleTask(NamespaceString nss,
                                                     size_t requestedSampleSize)
    : _spec{
          .nss = std::move(nss),
          .requestedSampleSize = requestedSampleSize,
          .sampleGenerationMethod = SamplingCEMethodEnum::kRandom,
          .samplingSource = SamplingSourceEnum::kOnTheFlySample,
          .topLevelSampleFieldNames = {},
      } {}

}  // namespace mongo::ce
