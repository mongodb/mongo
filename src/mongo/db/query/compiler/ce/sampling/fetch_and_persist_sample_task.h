// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/namespace_string.h"
#include "mongo/db/query/compiler/ce/persistence/psame_task.h"
#include "mongo/db/query/compiler/ce/sampling/sample_spec.h"
#include "mongo/util/modules.h"

#include <cstddef>

namespace mongo::ce {

/**
 * Asks PSAME to draw a fresh sample of a collection and persist it.
 */
class [[MONGO_MOD_PUBLIC]] FetchAndPersistSampleTask final : public PSAMETask {
public:
    /**
     * Asks to persist a sample of 'requestedSampleSize' documents of the collection 'nss' names.
     *
     * TODO SERVER-139904: Consider taking the UUID instead of the nss that may change.
     */
    FetchAndPersistSampleTask(NamespaceString nss, size_t requestedSampleSize);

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
