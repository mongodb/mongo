// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/query/compiler/ce/persistence/psame_task.h"
#include "mongo/db/query/compiler/ce/sampling/sample_spec.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/modules.h"

#include <utility>

namespace mongo::ce {

/**
 * Asks PSAME to draw a fresh sample of a collection and persist it.
 */
class [[MONGO_MOD_PUBLIC]] FetchAndPersistSampleTask final : public PSAMETask {
public:
    /**
     * Create a task to fetch and persist a sample described by 'spec'.
     */
    explicit FetchAndPersistSampleTask(SampleSpec spec) : _spec(std::move(spec)) {
        tassert(14124900,
                "FetchAndPersistSampleTask requires a spec that has 'expectedUuid' set",
                _spec.expectedUuid);
    }

    /**
     * The sample to draw and persist, as SampleManager::refresh() takes it.
     */
    const SampleSpec& spec() const {
        return _spec;
    }

private:
    const SampleSpec _spec;
};

}  // namespace mongo::ce
