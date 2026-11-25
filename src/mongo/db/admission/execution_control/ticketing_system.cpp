// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/admission/execution_control/ticketing_system.h"

#include "mongo/base/error_codes.h"
#include "mongo/bson/json.h"
#include "mongo/db/admission/app_name_exemption_matcher.h"
#include "mongo/db/admission/execution_control/execution_admission_context.h"
#include "mongo/db/admission/execution_control/execution_control_heuristic_parameters_gen.h"
#include "mongo/db/admission/execution_control/execution_control_parameters_gen.h"
#include "mongo/db/admission/execution_control/throughput_probing_gen.h"
#include "mongo/db/admission/ticketing/ticketholder.h"
#include "mongo/db/client.h"
#include "mongo/db/commands/test_commands_enabled.h"
#include "mongo/logv2/log.h"
#include "mongo/rpc/metadata/client_metadata.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/decorable.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/processinfo.h"

#include <array>
#include <cstddef>
#include <mutex>
#include <string_view>
#include <utility>

#include <fmt/format.h>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kStorage

namespace mongo::admission::execution_control {

namespace {

// Holds every non-exempt ticket for data.holdTimeMS once it's acquired, so tests can make
// admissions deterministically last longer. If data.comment is provided, only operations with a
// matching comment are held. If data.appName is provided, only operations whose client application
// name starts with it are held. If data.backgroundTasksOnly is true, only background tasks are
// held.
MONGO_FAIL_POINT_DEFINE(executionControlHoldTicketAfterAcquisition);

const auto ticketingSystemDecoration =
    mongo::ServiceContext::declareDecoration<std::unique_ptr<TicketingSystem>>();

template <typename Updater>
Status updateSettings(const std::string& op, Updater&& updater) {
    // Global mutex to serialize updates to any ticketing system settings via the server parameters.
    // This ensures that operations like changing the algorithm and changing the concurrent write
    // transactions value do not race with each other.
    static std::mutex mutex;
    std::lock_guard<std::mutex> lock(mutex);

    if (auto client = Client::getCurrent()) {
        auto ticketingSystem = TicketingSystem::get(client->getServiceContext());

        if (!ticketingSystem) {
            auto message =
                fmt::format("Attempting to modify {} on an instance without execution control", op);
            return {ErrorCodes::IllegalOperation, message};
        }

        return updater(client, ticketingSystem);
    }

    warnIfSetWithoutClient(op);
    return Status::OK();
}

void warnIfDynamicAdjustmentEnabled(TicketingSystem* ticketingSystem,
                                    const std::string& serverParameter) {
    if (!ticketingSystem->isRuntimeResizable()) {
        LOGV2_WARNING(11280900,
                      "Updating {serverParameter} while a dynamic adjustment algorithm (e.g., "
                      "throughputProbing) is active. The new value will be stored but may not take "
                      "effect until the algorithm is changed.",
                      "serverParameter"_attr = serverParameter);
    }
}

void warnIfPrioritizationDisabled(TicketingSystem* ticketingSystem,
                                  const std::string& serverParameter) {
    if (!ticketingSystem->usesPrioritization()) {
        LOGV2_WARNING(11280901,
                      "Updating {serverParameter} while the execution control concurrency "
                      "adjustment algorithm is using a single pool without prioritization. The new "
                      "value will be stored but will not take effect.",
                      "serverParameter"_attr = serverParameter);
    }
}

Status checkPrioritizationTransition(bool oldStateUsesPrioritization,
                                     bool newStateUsesPrioritization) {
    const bool transitioningAwayFromPrioritization =
        oldStateUsesPrioritization && !newStateUsesPrioritization;

    if (transitioningAwayFromPrioritization &&
        (gConcurrentReadLowPriorityTransactions.load() == 0 ||
         gConcurrentWriteLowPriorityTransactions.load() == 0)) {
        return Status{ErrorCodes::IllegalOperation,
                      "Cannot transition to not use prioritization when low-priority read or write "
                      "tickets are set to 0"};
    }
    return Status::OK();
}

VersionedValue<std::vector<std::string>> executionControlDeprioritizationExemptions;

struct ClientDeprioritizationState {
    admission::AppNameExemptionMatcher matcher{executionControlDeprioritizationExemptions};
};

const auto getDeprioritizationState = Client::declareDecoration<ClientDeprioritizationState>();

bool isClientDeprioritizationExempted(Client* client) {
    return getDeprioritizationState(client).matcher.isExempted(client);
}

}  // namespace

namespace throughput_probing {
/**
 * on_update callback for the throughputProbingConcurrencyAdjustmentIntervalMillis parameter.
 * Updates the throughput probing periodic job's interval.
 */
Status onUpdateConcurrencyAdjustmentIntervalMillis(const int32_t& newValue) {
    if (hasGlobalServiceContext()) {
        auto* ticketingSystem = TicketingSystem::get(getGlobalServiceContext());
        if (ticketingSystem) {
            ticketingSystem->setProbingPeriod(Milliseconds{newValue});
        }
    }
    return Status::OK();
}

}  // namespace throughput_probing

Status TicketingSystem::NormalPrioritySettings::updateWriteMaxQueueDepth(
    std::int32_t newWriteMaxQueueDepth) {
    return updateSettings("write max queue depth", [=](Client*, TicketingSystem* ticketingSystem) {
        ticketingSystem->setMaxQueueDepth(
            AdmissionContext::Priority::kNormal, OperationType::kWrite, newWriteMaxQueueDepth);
        return Status::OK();
    });
}

Status TicketingSystem::NormalPrioritySettings::updateReadMaxQueueDepth(
    std::int32_t newReadMaxQueueDepth) {
    return updateSettings("read max queue depth", [=](Client*, TicketingSystem* ticketingSystem) {
        ticketingSystem->setMaxQueueDepth(
            AdmissionContext::Priority::kNormal, OperationType::kRead, newReadMaxQueueDepth);
        return Status::OK();
    });
}

Status TicketingSystem::NormalPrioritySettings::updateConcurrentWriteTransactions(
    const int32_t& newWriteTransactions) {
    const auto spName = "concurrent write transactions limit";
    return updateSettings(spName, [&](Client* client, TicketingSystem* ticketingSystem) {
        warnIfDynamicAdjustmentEnabled(ticketingSystem, spName);

        ticketingSystem->setConcurrentTransactions(client->getOperationContext(),
                                                   AdmissionContext::Priority::kNormal,
                                                   OperationType::kWrite,
                                                   newWriteTransactions);
        return Status::OK();
    });
}

Status TicketingSystem::NormalPrioritySettings::updateConcurrentReadTransactions(
    const int32_t& newReadTransactions) {
    const auto spName = "concurrent read transactions limit";
    return updateSettings(spName, [&](Client* client, TicketingSystem* ticketingSystem) {
        warnIfDynamicAdjustmentEnabled(ticketingSystem, spName);

        ticketingSystem->setConcurrentTransactions(client->getOperationContext(),
                                                   AdmissionContext::Priority::kNormal,
                                                   OperationType::kRead,
                                                   newReadTransactions);
        return Status::OK();
    });
}

Status TicketingSystem::NormalPrioritySettings::validateConcurrentWriteTransactions(
    const int32_t& newWriteTransactions) {
    if (!getTestCommandsEnabled() && newWriteTransactions < 5) {
        return Status(ErrorCodes::BadValue,
                      "Concurrent write transactions limit must be greater than or equal to 5.");
    }
    return Status::OK();
}

Status TicketingSystem::NormalPrioritySettings::validateConcurrentReadTransactions(
    const int32_t& newReadTransactions) {
    if (!getTestCommandsEnabled() && newReadTransactions < 5) {
        return Status(ErrorCodes::BadValue,
                      "Concurrent read transactions limit must be greater than or equal to 5.");
    }
    return Status::OK();
}

Status TicketingSystem::validateConcurrencyAdjustmentAlgorithm(const std::string& name) try {
    idl::deserialize<ExecutionControlConcurrencyAdjustmentAlgorithmEnum>(
        name, IDLParserContext{"executionControlConcurrencyAdjustmentAlgorithm"});
    return Status::OK();
} catch (const DBException& ex) {
    return ex.toStatus();
}

Status TicketingSystem::LowPrioritySettings::updateWriteMaxQueueDepth(
    std::int32_t newWriteMaxQueueDepth) {
    const auto spName = "low priority write max queue depth";
    return updateSettings(spName, [=](Client*, TicketingSystem* ticketingSystem) {
        warnIfPrioritizationDisabled(ticketingSystem, spName);

        ticketingSystem->setMaxQueueDepth(
            AdmissionContext::Priority::kLow, OperationType::kWrite, newWriteMaxQueueDepth);
        return Status::OK();
    });
}

Status TicketingSystem::LowPrioritySettings::updateReadMaxQueueDepth(
    std::int32_t newReadMaxQueueDepth) {
    const auto spName = "low priority read max queue depth";
    return updateSettings(spName, [=](Client*, TicketingSystem* ticketingSystem) {
        warnIfPrioritizationDisabled(ticketingSystem, spName);

        ticketingSystem->setMaxQueueDepth(
            AdmissionContext::Priority::kLow, OperationType::kRead, newReadMaxQueueDepth);
        return Status::OK();
    });
}

Status TicketingSystem::LowPrioritySettings::updateConcurrentWriteTransactions(
    const int32_t& newWriteTransactions) {
    const auto spName = "low priority concurrent write transactions limit";
    return updateSettings(spName, [&](Client* client, TicketingSystem* ticketingSystem) {
        warnIfPrioritizationDisabled(ticketingSystem, spName);

        ticketingSystem->setConcurrentTransactions(client->getOperationContext(),
                                                   AdmissionContext::Priority::kLow,
                                                   OperationType::kWrite,
                                                   newWriteTransactions);
        return Status::OK();
    });
}

Status TicketingSystem::LowPrioritySettings::updateConcurrentReadTransactions(
    const int32_t& newReadTransactions) {
    const auto spName = "low priority concurrent read transactions limit";
    return updateSettings(spName, [&](Client* client, TicketingSystem* ticketingSystem) {
        warnIfPrioritizationDisabled(ticketingSystem, spName);

        ticketingSystem->setConcurrentTransactions(client->getOperationContext(),
                                                   AdmissionContext::Priority::kLow,
                                                   OperationType::kRead,
                                                   newReadTransactions);
        return Status::OK();
    });
}

Status TicketingSystem::LowPrioritySettings::validateConcurrentWriteTransactions(
    const int32_t& newWriteTransactions) {
    if (newWriteTransactions < 0 &&
        newWriteTransactions != TicketingSystem::kUnsetLowPriorityConcurrentTransactionsValue) {
        return Status(ErrorCodes::BadValue,
                      "Invalid value for 'executionControlConcurrentWriteLowPriorityTransactions': "
                      "must be >= 0, or -1 to use the number of logical CPU cores.");
    }
    return Status::OK();
}

Status TicketingSystem::LowPrioritySettings::validateConcurrentReadTransactions(
    const int32_t& newReadTransactions) {
    if (newReadTransactions < 0 &&
        newReadTransactions != TicketingSystem::kUnsetLowPriorityConcurrentTransactionsValue) {
        return Status(ErrorCodes::BadValue,
                      "Invalid value for 'executionControlConcurrentReadLowPriorityTransactions': "
                      "must be >= 0, or -1 to use the number of logical CPU cores.");
    }
    return Status::OK();
}

Status TicketingSystem::updateConcurrencyAdjustmentAlgorithm(std::string algorithmName) {
    return updateSettings("concurrency adjustment algorithm",
                          [&](Client* client, TicketingSystem* ticketingSystem) {
                              ticketingSystem->setConcurrencyAdjustmentAlgorithm(
                                  client->getOperationContext(), algorithmName);
                              return Status::OK();
                          });
}

Status TicketingSystem::updateDeprioritizationGate(bool enabled) {
    return updateSettings("deprioritization gate",
                          [&](Client* client, TicketingSystem* ticketingSystem) {
                              return ticketingSystem->setDeprioritizationGate(enabled);
                          });
}

Status TicketingSystem::updateHeuristicDeprioritization(bool enabled) {
    return updateSettings("heuristic deprioritization",
                          [&](Client* client, TicketingSystem* ticketingSystem) {
                              return ticketingSystem->setHeuristicDeprioritization(enabled);
                          });
}

Status TicketingSystem::updateBackgroundTasksDeprioritization(bool enabled) {
    return updateSettings("background tasks deprioritization",
                          [&](Client* client, TicketingSystem* ticketingSystem) {
                              return ticketingSystem->setBackgroundTasksDeprioritization(enabled);
                          });
}

int TicketingSystem::resolveLowPriorityTickets(const Atomic<int32_t>& serverParam) {
    const int loadedValue = serverParam.load();

    return loadedValue == kUnsetLowPriorityConcurrentTransactionsValue
        ? static_cast<int32_t>(ProcessInfo::getNumLogicalCores())
        : loadedValue;
}

TicketingSystem* TicketingSystem::get(ServiceContext* svcCtx) {
    return ticketingSystemDecoration(svcCtx).get();
}

void TicketingSystem::use(ServiceContext* svcCtx,
                          std::unique_ptr<TicketingSystem> newTicketingSystem) {
    ticketingSystemDecoration(svcCtx) = std::move(newTicketingSystem);
}

TicketingSystem::TicketingSystem(
    ServiceContext* svcCtx,
    RWTicketHolder normal,
    RWTicketHolder low,
    ExecutionControlConcurrencyAdjustmentAlgorithmEnum concurrencyAdjustmentAlgorithm)
    : _state({.usesThroughputProbing = concurrencyAdjustmentAlgorithm ==
                  ExecutionControlConcurrencyAdjustmentAlgorithmEnum::kThroughputProbing,

              .deprioritization = {.gate = gDeprioritizationGate.load(),
                                   .heuristic = gHeuristicDeprioritization.load(),
                                   .backgroundTasks = gBackgroundTasksDeprioritization.load()}}),
      _throughputProbing(svcCtx, normal.read.get(), normal.write.get()) {
    _holders[static_cast<size_t>(AdmissionContext::Priority::kNormal)] = std::move(normal);
    _holders[static_cast<size_t>(AdmissionContext::Priority::kLow)] = std::move(low);
};

bool TicketingSystem::isRuntimeResizable() const {
    return !_state.loadRelaxed().usesThroughputProbing;
}

bool TicketingSystem::usesPrioritization() const {
    return _state.loadRelaxed().usesPrioritization();
}

void TicketingSystem::setMaxQueueDepth(AdmissionContext::Priority p,
                                       OperationType o,
                                       int32_t depth) {
    auto* holder = _getHolder(p, o);
    invariant(holder != nullptr);
    holder->setMaxQueueDepth(depth);
}

void TicketingSystem::setConcurrentTransactions(OperationContext* opCtx,
                                                AdmissionContext::Priority p,
                                                OperationType o,
                                                int32_t transactions) {
    auto* holder = _getHolder(p, o);
    invariant(holder != nullptr);
    holder->resize(opCtx, transactions, Date_t::max());
}

void TicketingSystem::setConcurrencyAdjustmentAlgorithm(OperationContext* opCtx,
                                                        std::string algorithmName) {
    const auto parsedAlgorithm =
        idl::deserialize<ExecutionControlConcurrencyAdjustmentAlgorithmEnum>(
            algorithmName, IDLParserContext{"executionControlConcurrencyAdjustmentAlgorithm"});

    const TicketingState oldState = _state.loadRelaxed();

    TicketingState newState = oldState;
    newState.usesThroughputProbing =
        (parsedAlgorithm == ExecutionControlConcurrencyAdjustmentAlgorithmEnum::kThroughputProbing);

    _state.store(newState);

    if (oldState.usesThroughputProbing == newState.usesThroughputProbing) {
        // No-op. Nothing has changed.
        return;
    }

    if (newState.usesThroughputProbing) {
        // Throughput probing needs to start. Apart from that, there is nothing more to update.
        _throughputProbing.start();
        return;
    }

    // There has been a change in the algorithm from throughput probing to fixed concurrency. We
    // should align the ticketholders size with the server parameter values.

    _throughputProbing.stop();

    setConcurrentTransactions(opCtx,
                              AdmissionContext::Priority::kNormal,
                              OperationType::kRead,
                              gConcurrentReadTransactions.load());
    setConcurrentTransactions(opCtx,
                              AdmissionContext::Priority::kNormal,
                              OperationType::kWrite,
                              gConcurrentWriteTransactions.load());
}

bool TicketingSystem::_shouldDeprioritize(OperationContext* opCtx,
                                          ExecutionAdmissionContext* admCtx,
                                          bool heuristicDeprioritizes) const {
    if (isClientDeprioritizationExempted(opCtx->getClient())) {
        admCtx->markedNonDeprioritizable();
        return false;
    }

    const auto priority = admCtx->getPriority();
    const auto taskType = admCtx->getTaskType();

    // Exempt priority is never deprioritized.
    if (priority == AdmissionContext::Priority::kExempt) {
        return false;
    }

    // NonDeprioritizable tasks are never deprioritized.
    if (taskType == ExecutionAdmissionContext::TaskType::NonDeprioritizable) {
        return false;
    }

    // We don't deprioritize operations within a multi-document transaction.
    if (opCtx->inMultiDocumentTransaction()) {
        return false;
    }

    // The operation is already low-priority (no-op).
    if (priority == AdmissionContext::Priority::kLow) {
        return false;
    }

    // Background tasks are always downgraded to low priority, if its deprioritization is enabled.
    // Otherwise, they are treated as normal priority bypassing the heuristic deprioritization.
    if (taskType == ExecutionAdmissionContext::TaskType::Background) {
        return _state.loadRelaxed().deprioritization.backgroundTasks;
    }

    // The heuristic must be enabled via its server parameter.
    if (!_state.loadRelaxed().deprioritization.heuristic) {
        return false;
    }

    return heuristicDeprioritizes;
}

Status TicketingSystem::_setDeprioritizationFlag(bool enabled,
                                                 std::function<void(TicketingState&)> setFlag) {
    const TicketingState oldState = _state.loadRelaxed();

    TicketingState newState = oldState;
    setFlag(newState);

    auto status =
        checkPrioritizationTransition(oldState.usesPrioritization(), newState.usesPrioritization());
    if (!status.isOK()) {
        return status;
    }

    _state.store(newState);
    return Status::OK();
}

Status TicketingSystem::setDeprioritizationGate(bool enabled) {
    return _setDeprioritizationFlag(
        enabled, [enabled](TicketingState& state) { state.deprioritization.gate = enabled; });
}

Status TicketingSystem::setHeuristicDeprioritization(bool enabled) {
    return _setDeprioritizationFlag(
        enabled, [enabled](TicketingState& state) { state.deprioritization.heuristic = enabled; });
}

Status TicketingSystem::setBackgroundTasksDeprioritization(bool enabled) {
    return _setDeprioritizationFlag(enabled, [enabled](TicketingState& state) {
        state.deprioritization.backgroundTasks = enabled;
    });
}

void TicketingSystem::_appendOperationStats(BSONObjBuilder& b, OperationType opType) const {
    const auto& nonDeprioritizableStats = opType == OperationType::kRead
        ? _operationStats.readNonDeprioritizable
        : _operationStats.writeNonDeprioritizable;
    const auto& deprioritizableStats = opType == OperationType::kRead
        ? _operationStats.readDeprioritizable
        : _operationStats.writeDeprioritizable;

    BSONObjBuilder nonDeprioritizableB(b.subobjStart(kNonDeprioritizableName));
    nonDeprioritizableStats.appendStats(nonDeprioritizableB);
    nonDeprioritizableB.done();

    BSONObjBuilder deprioritizableB(b.subobjStart(kDeprioritizableName));
    deprioritizableStats.appendStats(deprioritizableB);
    deprioritizableB.done();
}

void TicketingSystem::_appendTicketHolderStats(BSONObjBuilder& b,
                                               std::string_view fieldName,
                                               bool prioritizationEnabled,
                                               const AdmissionContext::Priority& priority,
                                               const std::unique_ptr<TicketHolder>& holder,
                                               OperationType opType,
                                               boost::optional<BSONObjBuilder>& opStats,
                                               int32_t& out,
                                               int32_t& available,
                                               int32_t& totalTickets) const {
    if (!opStats.is_initialized()) {
        opStats.emplace();
    }
    BSONObjBuilder bb(opStats->subobjStart(fieldName));
    holder->appendTicketStats(bb);
    holder->appendHolderStats(bb);
    auto obj = bb.done();
    // Totalization of tickets for the aggregate only if prioritization is enabled.
    if (priority == AdmissionContext::Priority::kNormal || prioritizationEnabled) {
        out += obj.getIntField("out");
        available += obj.getIntField("available");
        totalTickets += obj.getIntField("totalTickets");
    }
    if (priority == AdmissionContext::Priority::kNormal) {
        BSONObjBuilder exemptBuilder(opStats->subobjStart(kExemptPriorityName));
        holder->appendExemptStats(opStats.value());
        exemptBuilder.done();
        // Report deprioritizable/non-deprioritizable operation stats in the normal holder.
        _appendOperationStats(opStats.value(), opType);
    }
}

void TicketingSystem::appendStats(BSONObjBuilder& b) const {
    boost::optional<BSONObjBuilder> readStats;
    boost::optional<BSONObjBuilder> writeStats;
    int32_t readOut = 0, readAvailable = 0, readTotalTickets = 0;
    int32_t writeOut = 0, writeAvailable = 0, writeTotalTickets = 0;
    bool pioritizationEnabled = usesPrioritization();
    _state.loadRelaxed().appendStats(b);
    b.append("totalDeprioritizations", _opsDeprioritized.loadRelaxed());
    b.append("totalMarkedNonDeprioritizable", _opsMarkedNonDeprioritizable.loadRelaxed());
    b.append("heuristicDeprioritizationThreshold",
             admission::execution_control::gHeuristicNumAdmissionsDeprioritizeThreshold.load());

    for (size_t i = 0; i < _holders.size(); ++i) {
        const auto priority = static_cast<AdmissionContext::Priority>(i);

        if (priority == AdmissionContext::Priority::kExempt) {
            // Do not report statistics for kExempt as they are included in the normal priority
            // pool. Also, low priority statistics should only be reported when prioritization is
            // enabled.
            continue;
        }

        const auto& rw = _holders[i];

        const auto& fieldName = priority == AdmissionContext::Priority::kNormal
            ? kNormalPriorityName
            : kLowPriorityName;
        if (rw.read) {
            _appendTicketHolderStats(b,
                                     fieldName,
                                     pioritizationEnabled,
                                     priority,
                                     rw.read,
                                     OperationType::kRead,
                                     readStats,
                                     readOut,
                                     readAvailable,
                                     readTotalTickets);
        }
        if (rw.write) {
            _appendTicketHolderStats(b,
                                     fieldName,
                                     pioritizationEnabled,
                                     priority,
                                     rw.write,
                                     OperationType::kWrite,
                                     writeStats,
                                     writeOut,
                                     writeAvailable,
                                     writeTotalTickets);
        }
    }
    if (readStats.is_initialized()) {
        readStats->append("out", readOut);
        readStats->append("available", readAvailable);
        readStats->append("totalTickets", readTotalTickets);
        readStats->done();
        b.append("read", readStats->obj());
    }
    if (writeStats.is_initialized()) {
        writeStats->appendNumber("out", writeOut);
        writeStats->appendNumber("available", writeAvailable);
        writeStats->appendNumber("totalTickets", writeTotalTickets);
        writeStats->done();
        b.append("write", writeStats->obj());
    }

    {
        BSONObjBuilder bbb(b.subobjStart("monitor"));
        _throughputProbing.appendStats(bbb);
        bbb.done();
    }

    {
        BSONObjBuilder histogramBuilder(b.subobjStart("admissions"));
        _admissionsHistogram.appendStats(histogramBuilder);
    }

    // Report finalized stats (CPU, elapsed, load shed) by deprioritizable/non-deprioritizable
    // classification. These are independent of read/write operation type.
    {
        BSONObjBuilder nonDeprioritizableB(b.subobjStart(kNonDeprioritizableName));
        _operationStats.nonDeprioritizable.appendStats(nonDeprioritizableB);
        nonDeprioritizableB.done();
    }
    {
        BSONObjBuilder deprioritizableB(b.subobjStart(kDeprioritizableName));
        _operationStats.deprioritizable.appendStats(deprioritizableB);
        deprioritizableB.done();
    }
}

int32_t TicketingSystem::numOfTicketsUsed() const {
    int32_t total = 0;
    for (const auto& rw : _holders) {
        if (rw.read) {
            total += rw.read->used();
        }
        if (rw.write) {
            total += rw.write->used();
        }
    }
    return total;
}

void TicketingSystem::finalizeOperationStats(OperationContext* opCtx,
                                             int64_t elapsedMicros,
                                             int64_t cpuUsageMicros) {
    auto maybeFinalizedStats =
        ExecutionAdmissionContext::get(opCtx).finalizeStats(cpuUsageMicros, elapsedMicros);

    // If stats were already finalized, skip to avoid double-counting.
    if (!maybeFinalizedStats) {
        return;
    }

    auto& finalizedStats = *maybeFinalizedStats;
    bool wasDeprioritized = finalizedStats.wasDeprioritized;

    // Multi-document transactions are exempt from deprioritization and hold resources for extended
    // periods by design. Exclude their delinquency stats to avoid inflating counters with noise.
    if (finalizedStats.wasInMultiDocTxn) {
        finalizedStats.clearDelinquencyStats();
    }

    // Increment ticket holder (normal and low priority) statistics counters.
    auto priority =
        wasDeprioritized ? AdmissionContext::Priority::kLow : AdmissionContext::Priority::kNormal;
    if (finalizedStats.readDelinquency.totalDelinquentAcquisitions.loadRelaxed() > 0) {
        _getHolder(priority, OperationType::kRead)
            ->incrementDelinquencyStats(finalizedStats.readDelinquency);
    }
    if (finalizedStats.writeDelinquency.totalDelinquentAcquisitions.loadRelaxed() > 0) {
        _getHolder(priority, OperationType::kWrite)
            ->incrementDelinquencyStats(finalizedStats.writeDelinquency);
    }
    auto addIfNonZero = [](auto& dst, const auto& src, auto guard) {
        if ((src.*guard).loadRelaxed() > 0) {
            dst += src;
        }
    };

    // Increment finalized stats (CPU, elapsed, load shed) - depend on deprioritizable
    // classification. Use one operator+= per bucket when either totalOpsFinished or
    // totalOpsLoadShed is set so shed-only ops roll up and a single snapshot is never merged twice.
    auto addFinalizedIfPresent = [](auto& dst, const auto& src) {
        if (src.totalOpsFinished.loadRelaxed() > 0 || src.totalOpsLoadShed.loadRelaxed() > 0) {
            dst += src;
        }
    };
    addFinalizedIfPresent(_operationStats.nonDeprioritizable, finalizedStats.nonDeprioritizable);
    addFinalizedIfPresent(_operationStats.deprioritizable, finalizedStats.deprioritizable);

    // Increment per-acquisition execution stats (deprioritizable/non-deprioritizable) by read/write
    // type.
    addIfNonZero(_operationStats.readNonDeprioritizable,
                 finalizedStats.readNonDeprioritizable,
                 &OperationExecutionStats::totalAdmissions);
    addIfNonZero(_operationStats.readDeprioritizable,
                 finalizedStats.readDeprioritizable,
                 &OperationExecutionStats::totalAdmissions);
    addIfNonZero(_operationStats.writeNonDeprioritizable,
                 finalizedStats.writeNonDeprioritizable,
                 &OperationExecutionStats::totalAdmissions);
    addIfNonZero(_operationStats.writeDeprioritizable,
                 finalizedStats.writeDeprioritizable,
                 &OperationExecutionStats::totalAdmissions);

    // Increment other global statistics counters.
    if (wasDeprioritized) {
        _opsDeprioritized.fetchAndAddRelaxed(1);
    }
    if (finalizedStats.wasMarkedNonDeprioritizable) {
        _opsMarkedNonDeprioritizable.fetchAndAddRelaxed(1);
    }

    // Record one per-operation wait-time sample into the histogram of each queue the operation
    // used. Operations that acquired a ticket without ever waiting contribute a 0us sample.
    {
        using Priority = AdmissionContext::Priority;
        static constexpr std::array<OperationType,
                                    static_cast<size_t>(
                                        execution_control::OperationType::kNumOperationTypes)>
            kOpTypes = {OperationType::kRead, OperationType::kWrite};
        static constexpr std::array<Priority,
                                    static_cast<size_t>(
                                        ExecutionAdmissionContext::QueueType::kNumQueueTypes)>
            kQueues = {Priority::kNormal, Priority::kLow};
        for (size_t opTypeIdx = 0; opTypeIdx < kOpTypes.size(); ++opTypeIdx) {
            for (size_t queueIdx = 0; queueIdx < kQueues.size(); ++queueIdx) {
                const auto& sample = finalizedStats.queueWaitSamples[opTypeIdx][queueIdx];
                if (!sample.touched) {
                    continue;
                }
                _getHolder(kQueues[queueIdx], kOpTypes[opTypeIdx])
                    ->recordQueueWaitTime(Microseconds{sample.totalQueuedMicros});
            }
        }
    }

    auto admissions = ExecutionAdmissionContext::get(opCtx).getAdmissions();
    if (admissions > 0) {
        _admissionsHistogram.record(admissions);
    }
}

boost::optional<Ticket> TicketingSystem::waitForTicketUntil(OperationContext* opCtx,
                                                            OperationType o,
                                                            Date_t until) const {
    ExecutionAdmissionContext* admCtx = &ExecutionAdmissionContext::get(opCtx);

    // Capture the multi-document transaction state at ticket acquisition.
    admCtx->setInMultiDocTxn(opCtx->inMultiDocumentTransaction());

    // For the purposes of metric classification, record whether this operation would have been
    // deprioritized according to the heuristic regardless of whether deprioritization is
    // actually enabled.
    const bool heuristicDeprioritizes =
        ExecutionAdmissionContext::shouldDeprioritize(admCtx->getAdmissionsExceedingYieldPeriod());
    if (admCtx->getPriority() != AdmissionContext::Priority::kExempt) {
        // Exempt acquisitions are never deprioritized heuristically, so they don't make a decision.
        admCtx->recordDeprioritizationDecision(heuristicDeprioritizes);
    }

    boost::optional<ScopedAdmissionPriority<ExecutionAdmissionContext>> executionPriority;

    auto effectivePriority = admCtx->getPriority();
    if (usesPrioritization()) {
        if (_shouldDeprioritize(opCtx, admCtx, heuristicDeprioritizes)) {
            executionPriority.emplace(opCtx, AdmissionContext::Priority::kLow);
            effectivePriority = AdmissionContext::Priority::kLow;
            admCtx->priorityLowered();
        }
    } else {
        // Fall back to the normal ticket pool for low-priority when prioritization is disabled.
        if (effectivePriority == AdmissionContext::Priority::kLow) {
            effectivePriority = AdmissionContext::Priority::kNormal;
        }
    }

    auto* holder = _getHolder(effectivePriority, o);
    invariant(holder);
    admCtx->setOperationType(o);

    if (opCtx->uninterruptibleLocksRequested_DO_NOT_USE()) {  // NOLINT
        return holder->waitForTicketUntilNoInterrupt_DO_NOT_USE(opCtx, admCtx, until);
    }

    auto ticket = holder->waitForTicketUntil(opCtx, admCtx, until);
    if (ticket && effectivePriority != AdmissionContext::Priority::kExempt) {
        executionControlHoldTicketAfterAcquisition.executeIf(
            [&](const BSONObj& data) {
                opCtx->sleepFor(Milliseconds{data["holdTimeMS"].safeNumberLong()});
            },
            [&](const BSONObj& data) {
                if (data["backgroundTasksOnly"].trueValue() &&
                    admCtx->getTaskType() != ExecutionAdmissionContext::TaskType::Background) {
                    return false;
                }
                if (const auto wantedAppName = data["appName"]; !wantedAppName.eoo()) {
                    const auto* clientMetadata = ClientMetadata::get(opCtx->getClient());
                    if (!clientMetadata ||
                        !clientMetadata->getApplicationName().starts_with(wantedAppName.str())) {
                        return false;
                    }
                }
                const auto wantedComment = data["comment"];
                if (wantedComment.eoo()) {
                    return true;
                }
                const auto comment = opCtx->getComment();
                return comment && comment->woCompare(wantedComment, false) == 0;
            });
    }
    return ticket;
}

void TicketingSystem::startThroughputProbe() {
    tassert(11132202,
            "The throughput probing parameter should be enabled. This is only safe to use for "
            "initialization purposes.",
            _state.loadRelaxed().usesThroughputProbing);

    _throughputProbing.start();
}

void TicketingSystem::setProbingPeriod(Milliseconds period) {
    _throughputProbing.setPeriod(period);
}

TicketHolder* TicketingSystem::_getHolder(AdmissionContext::Priority p, OperationType o) const {
    switch (p) {
        case AdmissionContext::Priority::kExempt:
            // Redirect kExempt priority to the normal ticket pool as it bypasses acquisition.
            return _getHolder(AdmissionContext::Priority::kNormal, o);
        case AdmissionContext::Priority::kNormal:
        case AdmissionContext::Priority::kLow: {
            const auto index = static_cast<size_t>(p);
            const auto& rwHolder = _holders[index];
            return (o == OperationType::kRead) ? rwHolder.read.get() : rwHolder.write.get();
        }
        case AdmissionContext::Priority::kPrioritiesCount:
            MONGO_UNREACHABLE_TASSERT(11697500);
    }
    MONGO_UNREACHABLE;
}

bool TicketingSystem::TicketingState::usesPrioritization() const {
    return deprioritization.isActive();
}

void TicketingSystem::TicketingState::appendStats(BSONObjBuilder& b) const {
    b.append("usesThroughputProbing", usesThroughputProbing);
    b.append("usesPrioritization", usesPrioritization());
    b.append("deprioritizationGate", deprioritization.gate);
    b.append("heuristicDeprioritization", deprioritization.heuristic);
    b.append("backgroundTasksDeprioritization", deprioritization.backgroundTasks);
}

void ExecutionControlDeprioritizationExemptions::append(OperationContext*,
                                                        BSONObjBuilder* bob,
                                                        std::string_view name) {
    admission::appendAppNameExemptionList(
        executionControlDeprioritizationExemptions.makeSnapshot(), bob, name);
}

Status ExecutionControlDeprioritizationExemptions::set(const BSONElement& value) {
    executionControlDeprioritizationExemptions.update(
        admission::parseAppNameExemptionList(value.Obj()));
    return Status::OK();
}

Status ExecutionControlDeprioritizationExemptions::setFromString(std::string_view str) {
    executionControlDeprioritizationExemptions.update(
        admission::parseAppNameExemptionList(fromjson(str)));
    return Status::OK();
}

}  // namespace mongo::admission::execution_control
