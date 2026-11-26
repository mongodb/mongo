// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/ce/persistence/psame_queue.h"

#include "mongo/base/error_codes.h"
#include "mongo/db/service_context.h"
#include "mongo/util/assert_util.h"

#include <utility>

namespace mongo {
namespace {

struct ServiceQueue {
    PSAMEQueue queue{PSAMEQueue::kServiceQueueCapacity};
};

const auto getServiceQueue = ServiceContext::declareDecoration<ServiceQueue>();
}  // namespace

PSAMEQueue& PSAMEQueue::get(ServiceContext* serviceContext) {
    return getServiceQueue(serviceContext).queue;
}

PSAMEQueue::PSAMEQueue(size_t capacity) : _queue({.maxQueueDepth = capacity}) {
    tassert(13542000, "PSAME queue capacity must be positive", capacity > 0);
}

bool PSAMEQueue::tryPush(std::unique_ptr<PSAMETask> task) {
    tassert(13542001, "PSAME task must not be null", task);
    try {
        return _queue.tryPush(std::move(task));
    } catch (const ExceptionFor<ErrorCodes::ProducerConsumerQueueEndClosed>&) {
        return false;
    }
}

std::unique_ptr<PSAMETask> PSAMEQueue::pop(Interruptible* interruptible) {
    tassert(13542002, "PSAME queue interruptible must not be null", interruptible);
    return _queue.pop(interruptible);
}

void PSAMEQueue::close() {
    _queue.closeConsumerEnd();
}

}  // namespace mongo
