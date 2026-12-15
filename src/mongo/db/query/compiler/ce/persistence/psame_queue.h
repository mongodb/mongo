// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/query/compiler/ce/persistence/psame_task.h"
#include "mongo/db/service_context.h"
#include "mongo/util/interruptible.h"
#include "mongo/util/modules.h"
#include "mongo/util/producer_consumer_queue.h"

#include <cstddef>
#include <memory>

namespace mongo {

/**
 * Bounded, in-memory task queue to schedule PSAME related tasks.
 */
class [[MONGO_MOD_PUBLIC]] PSAMEQueue {
public:
    // Capacity of the queue each ServiceContext holds.
    // TODO SERVER-139890: Make the capacity configurable.
    static constexpr size_t kServiceQueueCapacity = 100;

    /**
     * Returns the service context's PSAME queue.
     */
    static PSAMEQueue& get(ServiceContext* serviceContext);

    // Capacity is measured in tasks, must be positive, and is fixed for the queue's lifetime.
    explicit PSAMEQueue(size_t capacity);

    virtual ~PSAMEQueue() = default;

    /**
     * Enqueues the given task.
     * Returns false if full or closed. Virtual so that tests can mock it.
     *
     * TODO SERVER-139874: Deduplicate tasks.
     */
    virtual bool tryPush(std::unique_ptr<PSAMETask> task);

    /**
     * Waits interruptibly for the next task in FIFO order.
     */
    std::unique_ptr<PSAMETask> pop(Interruptible* interruptible);

    /**
     * Permanently closes both ends.
     */
    void close();

private:
    MultiProducerSingleConsumerQueue<std::unique_ptr<PSAMETask>> _queue;
};

}  // namespace mongo
