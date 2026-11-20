// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/memory_tracking/query_memory_load_shedding.h"

#include "mongo/db/client.h"
#include "mongo/db/curop.h"
#include "mongo/db/memory_tracking/operation_memory_usage_tracker.h"
#include "mongo/db/memory_tracking/query_memory_load_shedding_gen.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/query/query_lifespan.h"
#include "mongo/db/server_options.h"
#include "mongo/db/service_context.h"
#include "mongo/db/shard_role/lock_manager/locker.h"
#include "mongo/db/shard_role/transaction_resources.h"
#include "mongo/db/topology/cluster_role.h"
#include "mongo/logv2/log.h"
#include "mongo/logv2/log_severity_suppressor.h"
#include "mongo/otel/metrics/metric_names.h"
#include "mongo/otel/metrics/metric_unit.h"
#include "mongo/otel/metrics/metrics_counter.h"
#include "mongo/otel/metrics/metrics_service.h"
#include "mongo/platform/atomic_word.h"
#include "mongo/platform/random.h"
#include "mongo/util/aligned.h"
#include "mongo/util/decorable.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/periodic_runner.h"
#include "mongo/util/processinfo.h"
#include "mongo/util/str.h"
#include "mongo/util/time_support.h"

#include <algorithm>
#include <cmath>
#include <memory>
#include <mutex>
#include <numbers>
#include <string>
#include <utility>
#include <vector>

#include <boost/optional.hpp>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kControl

namespace mongo {

AtomicWord<std::int32_t> gQueryMemoryLoadSheddingLowMarkPercent{
    QueryMemoryLoadSheddingLowMarkParameter::kDataDefault};
AtomicWord<std::int32_t> gQueryMemoryLoadSheddingHighMarkPercent{
    QueryMemoryLoadSheddingHighMarkParameter::kDataDefault};

namespace {

// Process-wide load-shedding state, published by the RSS monitor and read at query checkpoints.
struct QueryMemoryLoadSheddingState {
    // Read on every interrupt check; written rarely (rssBytes by the monitor ~10x/s, memLimitBytes
    // once). Kept together as read-mostly data.
    AtomicWord<int64_t> rssBytes{-1};  // -1: monitor has not published a sample yet (no signal).
    AtomicWord<int64_t> memLimitBytes{0};

    // Written (fetchAndAdd) on every shed. On its own cache line so those writes don't invalidate
    // the read-hot rssBytes/memLimitBytes line for the interrupt-check path (avoids false sharing).
    CacheExclusive<AtomicWord<long long>> operationsShed{0};
    // Tracked memory held by shed operations, across all shed paths.
    CacheExclusive<AtomicWord<long long>> bytesShed{0};

    // Cursors reaped while idle, and the tracked memory they held. These totals are also included
    // in 'operationsShed' but tracked separately to distinguish the different classes of shedding.
    struct IdleShedCounters {
        AtomicWord<long long> cursors{0};
        AtomicWord<long long> bytes{0};
    };
    CacheExclusive<IdleShedCounters> idleShed{};
};
const auto getProcessState = ServiceContext::declareDecoration<QueryMemoryLoadSheddingState>();

// Per-query load-shedding bookkeeping for the op's own interrupt checks (eligibility) and for idle
// cursors (eligibility and dt baseline). Scoped to the query's QueryLifespan (not the
// OperationContext) so it is set once on the originating command and survives that query's getMores
// and idle periods. The queued-operation sweep must not read it: the lifespan slot is rewritten by
// the op's thread without the ClientLock, so the sweep uses RequestShedState below instead.
struct LoadSheddingOpState {
    // Opt-in eligibility (see is/markOperationQueryMemorySheddingEligible). Defaults false. The
    // flag is one-way. Writes are protected separately by the write-intent lock check in
    // isShedCandidate(), not by this flag.
    bool isEligible() const {
        return _eligible.loadRelaxed();
    }
    void markEligible() {
        _eligible.storeRelaxed(true);
    }

    // Wall-clock time of the previous shed evaluation, used to compute dt. Initialized by the
    // first shedding check. Relaxed access is sufficient -- timing inaccuracies just skew the shed
    // probability.
    Date_t lastEvalTime() const {
        return Date_t::fromMillisSinceEpoch(_lastEvalTimeMillis.loadRelaxed());
    }
    void setLastEvalTime(Date_t t) {
        _lastEvalTimeMillis.storeRelaxed(t.toMillisSinceEpoch());
    }

private:
    AtomicWord<bool> _eligible{false};
    AtomicWord<long long> _lastEvalTimeMillis{0};
};
const auto getOpState = QueryLifespan::declareOpCtxDecoration<LoadSheddingOpState>();

// Shed state for one request, read by both the op's interrupt checks and the queued-operation
// sweep. It is an OperationContext decoration rather than a QueryLifespan one because the sweep
// runs on the monitor thread and must not read the lifespan slot, which the op's thread rewrites
// without the ClientLock. The dt baseline is shared so each interval is charged once as an op moves
// between running and queued. The eligibility flag is a copy of the lifespan's, set by
// markOperationQueryMemorySheddingEligible.
struct RequestShedState {
    bool isEligible() const {
        return _eligible.loadRelaxed();
    }
    void markEligible() {
        _eligible.storeRelaxed(true);
    }
    Date_t lastEvalTime() const {
        return Date_t::fromMillisSinceEpoch(_lastEvalTimeMillis.loadRelaxed());
    }
    void setLastEvalTime(Date_t t) {
        _lastEvalTimeMillis.storeRelaxed(t.toMillisSinceEpoch());
    }

private:
    AtomicWord<bool> _eligible{false};
    AtomicWord<long long> _lastEvalTimeMillis{0};
};
const auto getRequestState = OperationContext::declareDecoration<RequestShedState>();

const ConstructorActionRegistererType<ServiceContext> onServiceContextCreate{
    "InitQueryMemoryLoadShedding", [](ServiceContext* ctx) {
        getProcessState(ctx).memLimitBytes.store(
            static_cast<int64_t>(ProcessInfo::getMemSizeBytes()));
    }};

// Minimum spacing between shed evaluations for one operation, to bound cost on the hot interrupt
// path. Skipped time accrues into the next dt, preserving the time-based probability.
constexpr Milliseconds kMinShedEvalInterval{1};

// Caps the dt charged in one shedding evaluation. This avoids a thundering herd of sheds if the
// whole system stalls. Instead we temporarily under-shed after a stall. Setting
// 'queryMemoryRssMonitorIntervalMillis' above this cap is not recommended because it will
// consistently under-shed queued operations.
constexpr Milliseconds kMaxShedEvalDt{1000};

// Holds the periodic monitor job for the lifetime of the ServiceContext.
struct QueryMemoryRssMonitorHolder {
    std::mutex mutex;
    std::shared_ptr<PeriodicJobAnchor> anchor;
    // Start time of the current active period, or none while inactive.
    boost::optional<Date_t> activeSince;
    // Total duration of completed active periods.
    Milliseconds completedActiveTime{0};
};
const auto getMonitorHolder = ServiceContext::declareDecoration<QueryMemoryRssMonitorHolder>();

// Duration of the current active period, clamped so a wall-clock step back can't shrink the total.
Milliseconds currentActiveTime(ServiceContext* serviceContext,
                               const QueryMemoryRssMonitorHolder& holder) {
    return std::max(Milliseconds{0},
                    serviceContext->getFastClockSource()->now() - *holder.activeSince);
}

// Test-only: overrides the RSS signal. Data {usagePercent: <int>} = percent of the memory limit.
MONGO_FAIL_POINT_DEFINE(queryMemoryPressureOverride);

// Test-only: forces the probabilistic roll to shed any otherwise-eligible operation.
MONGO_FAIL_POINT_DEFINE(queryMemoryLoadSheddingAlwaysShed);

bool sheddingConfigured() {
    return gQueryMemoryLoadSheddingLowMarkPercent.loadRelaxed() >= 0;
}

// Shed only on data-bearing processes (shards, config servers, standalone/replica-set mongods).
bool loadSheddingSupportedOnThisProcess() {
    return !serverGlobalParams.clusterRole.hasExclusively(ClusterRole::RouterServer);
}

bool sheddingActive() {
    return loadSheddingSupportedOnThisProcess() && sheddingConfigured();
}

// The configured idle-cursor sweep period.
Milliseconds idleShedInterval() {
    return Milliseconds(gQueryMemoryIdleCursorSheddingIntervalMillis.loadRelaxed());
}

// The current RSS signal in bytes, honoring the test-only override. Returns -1 when no signal.
int64_t effectiveRssBytes(const QueryMemoryLoadSheddingState& processState) {
    if (auto sfp = queryMemoryPressureOverride.scoped(); MONGO_unlikely(sfp.isActive())) {
        const long long pct = sfp.getData()["usagePercent"].safeNumberLong();
        return processState.memLimitBytes.loadRelaxed() * pct / 100;
    }
    return processState.rssBytes.loadRelaxed();
}

// Export-only OTel mirror of operationsShed for fleet-wide monitoring; the in-process atomic
// remains the source of truth for serverStatus (opcounters pattern). RSS and the memory limit are
// not mirrored: process RSS is already serverStatus().mem.resident, and the memory limit is
// available via hostInfo, so a dashboard can compute RSS-vs-limit from those. Created lazily and
// stashed on first use (after MetricsService is up).
otel::metrics::Counter<int64_t>& operationsShedCounter() {
    static auto& counter = otel::metrics::MetricsService::instance().createInt64Counter(
        otel::metrics::MetricNames::kQueryMemoryLoadSheddingOperationsShed,
        "Operations load-shed due to query-memory pressure",
        otel::metrics::MetricUnit::kOperations);
    return counter;
}

otel::metrics::Counter<int64_t>& bytesShedCounter() {
    static auto& counter = otel::metrics::MetricsService::instance().createInt64Counter(
        otel::metrics::MetricNames::kQueryMemoryLoadSheddingBytesShed,
        "Tracked query memory held by operations shed due to query-memory pressure",
        otel::metrics::MetricUnit::kBytes);
    return counter;
}

// The pressure inputs for one shed evaluation, read together so a single decision is
// self-consistent.
struct PressureSnapshot {
    int64_t rssBytes = -1;
    int64_t memLimitBytes = 0;
    int32_t lowMarkPercent = -1;

    // False when there is no signal yet or RSS is at/below the low mark, i.e. nothing is shed.
    bool aboveLowMark() const {
        return rssBytes >= 0 && memLimitBytes > 0 &&
            rssBytes > memLimitBytes * lowMarkPercent / 100;
    }
};

PressureSnapshot samplePressure(const QueryMemoryLoadSheddingState& processState) {
    return {effectiveRssBytes(processState),
            processState.memLimitBytes.loadRelaxed(),
            gQueryMemoryLoadSheddingLowMarkPercent.loadRelaxed()};
}

// The probabilistic shedding decision -- dt bookkeeping plus the PRNG draw. Assumes the caller
// has established that shedding is enabled, that 'pressure' is above the low mark, and that
// 'opTrackedBytes' is positive.
template <typename Baseline>
bool rollForShed(const PressureSnapshot& pressure,
                 Baseline& opState,
                 int64_t opTrackedBytes,
                 Date_t now,
                 PseudoRandom& prng) {
    // Test-only: shed deterministically, bypassing the dt gates below so tests don't depend on
    // evaluation timing.
    if (MONGO_unlikely(queryMemoryLoadSheddingAlwaysShed.shouldFail())) {
        return true;
    }

    // No dt baseline yet (see LoadSheddingOpState::lastEvalTime): don't shed, just start the clock.
    const Date_t lastEvalTime = opState.lastEvalTime();
    if (lastEvalTime == Date_t{}) {
        opState.setLastEvalTime(now);
        return false;
    }

    // Throttle: don't update the clock, so the time accrues into the next dt.
    Milliseconds dt = now - lastEvalTime;
    if (dt < kMinShedEvalInterval) {
        return false;
    }
    dt = std::min(dt, kMaxShedEvalDt);
    opState.setLastEvalTime(now);

    const double p = query_memory_load_shedding_detail::shedProbability(
        pressure.rssBytes,
        pressure.memLimitBytes,
        opTrackedBytes,
        pressure.lowMarkPercent,
        gQueryMemoryLoadSheddingHighMarkPercent.loadRelaxed(),
        gQueryMemoryLoadSheddingSizeReferenceBytes.loadRelaxed(),
        dt);
    if (p <= 0.0) {
        return false;
    }

    // A cheap integer-draw roll on the caller's warm PRNG.
    return prng.trueWithProbability(p);
}

bool isShedCandidate(OperationContext* opCtx, bool eligible, int64_t opTrackedBytes) {
    // Operations opt in to load shedding via markOperationQueryMemorySheddingEligible.
    if (!eligible) {
        return false;
    }
    // An operation with no tracked memory has zero shed probability and is never a shedding target
    // (e.g. a cursor that has already spilled its memory). Excluding it here also keeps the
    // always-shed test failpoint from shedding it.
    if (opTrackedBytes <= 0) {
        return false;
    }
    // Never shed an operation that has taken a write-intent (IX/X) global lock: it has begun (or is
    // in) a write, and shedding would surface a RetriableError after a partial, non-idempotent
    // write. This is a sticky, one-way signal on the Locker that survives yields, and is atomic so
    // the queued-operation sweep can read it from another thread. It also latches on a global S
    // lock, which only fsyncLock takes, so it excludes no shed-eligible read.
    return !shard_role_details::getLocker(opCtx)->wasGlobalLockTakenInModeConflictingWithWrites();
}

// Everything the shed log line reports. recordShed() fills it while the caller still holds the
// ClientLock (CurOp reads need it), and the sweep logs it after releasing the locks so log I/O
// never blocks client creation/teardown, currentOp or killOp.
struct ShedLogParams {
    logv2::LogSeverity severity;
    OperationId opId;
    std::string ns;
    BSONObj command;
    std::string planSummary;
    bool waitingForTicket;
    int64_t rssBytes;
    int64_t opTrackedBytes;
    long long total;
};

// Counter updates for a shed. Returns parameters for the caller to log, or none when the line
// would be suppressed.
boost::optional<ShedLogParams> recordShed(QueryMemoryLoadSheddingState& processState,
                                          OperationContext* opCtx,
                                          const PressureSnapshot& pressure,
                                          int64_t opTrackedBytes,
                                          bool waitingForTicket) {
    const long long total = processState.operationsShed->fetchAndAdd(1) + 1;
    operationsShedCounter().add(1);
    processState.bytesShed->fetchAndAdd(opTrackedBytes);
    bytesShedCounter().add(opTrackedBytes);
    // Rate-limit to one full line per second to avoid flooding the log under sustained pressure;
    // subsequent lines within the second drop to a debug severity.
    static logv2::SeveritySuppressor logSeverity{
        Seconds{1}, logv2::LogSeverity::Warning(), logv2::LogSeverity::Debug(2)};
    const auto severity = logSeverity();
    if (!logv2::shouldLog(MONGO_LOGV2_DEFAULT_COMPONENT, severity)) {
        return boost::none;
    }
    const auto* curOp = CurOp::get(opCtx);
    return ShedLogParams{severity,
                         opCtx->getOpID(),
                         toStringForLogging(curOp->getNSS()),
                         curOp->opDescription().getOwned(),
                         std::string{curOp->getPlanSummary()},
                         waitingForTicket,
                         pressure.rssBytes,
                         opTrackedBytes,
                         total};
}

void logShed(const ShedLogParams& e) {
    LOGV2_DEBUG(13033300,
                e.severity.toInt(),
                "Load-shedding a memory-tracked operation: process memory is under pressure",
                "opId"_attr = e.opId,
                "ns"_attr = e.ns,
                "command"_attr = redact(e.command),
                "planSummary"_attr = e.planSummary,
                "waitingForTicket"_attr = e.waitingForTicket,
                "currentUsageBytes"_attr = e.rssBytes,
                "opTrackedBytes"_attr = e.opTrackedBytes,
                "operationsShed"_attr = e.total);
}

// OTel mirrors of the idle-cursor shed counters, following operationsShedCounter() above.
otel::metrics::Counter<int64_t>& idleCursorsShedCounter() {
    static auto& counter = otel::metrics::MetricsService::instance().createInt64Counter(
        otel::metrics::MetricNames::kQueryMemoryLoadSheddingIdleCursorsShed,
        "Idle cursors reaped due to query-memory pressure",
        otel::metrics::MetricUnit::kOperations);
    return counter;
}

otel::metrics::Counter<int64_t>& idleCursorBytesShedCounter() {
    static auto& counter = otel::metrics::MetricsService::instance().createInt64Counter(
        otel::metrics::MetricNames::kQueryMemoryLoadSheddingIdleCursorBytesShed,
        "Tracked query memory reclaimed by reaping idle cursors",
        otel::metrics::MetricUnit::kBytes);
    return counter;
}

// Samples the process RSS once and publishes it as the current signal.
void publishRssSample(ServiceContext* serviceContext) {
    const int64_t rssBytes = static_cast<int64_t>(ProcessInfo{}.getResidentSize()) * 1024 * 1024;
    getProcessState(serviceContext).rssBytes.store(rssBytes);
}

}  // namespace

namespace query_memory_load_shedding_detail {

double shedProbability(int64_t rssBytes,
                       int64_t memLimitBytes,
                       int64_t opTrackedBytes,
                       int32_t lowMarkPercent,
                       int32_t highMarkPercent,
                       int64_t sizeReferenceBytes,
                       Milliseconds sinceLastCheck) {
    // Per-check shed probability, modeled as a Poisson process.
    // clang-format off
    //   pressure = clamp((rss/memLimit*100 - lowPct) / (highPct - lowPct), 0, 1)
    //   size     = opBytes / sizeRefBytes                    (unbounded above)
    //   hazard   = ln(2) * size * pressure / (1 - pressure)  (per-sec rate; diverges at high mark)
    //   p        = 1 - exp(-hazard * dtSeconds)
    // clang-format on
    // p is the probability of at least one shed event within dtSeconds -- the closed-form survival
    // of a Poisson process (P(N=0) = exp(-hazard*dt)), so no numerical integration is needed.
    // hazard is recomputed from current inputs at each checkpoint, so treating it as constant over
    // the short dt and composing the per-interval probabilities reconstructs the time-varying
    // integral. The ln(2) factor makes a reference-size op at mid-pressure a one-second shed
    // half-life; larger ops are shed proportionally faster. See README.
    if (lowMarkPercent < 0 || memLimitBytes <= 0 || rssBytes < 0 ||
        highMarkPercent <= lowMarkPercent || sizeReferenceBytes <= 0 || opTrackedBytes <= 0) {
        return 0.0;
    }

    const double usagePercent = 100.0 * static_cast<double>(rssBytes) / memLimitBytes;
    const double pressure =
        std::clamp((usagePercent - lowMarkPercent) / (highMarkPercent - lowMarkPercent), 0.0, 1.0);
    if (pressure <= 0.0) {
        return 0.0;  // at/below the low mark
    }
    if (pressure >= 1.0) {
        return 1.0;  // at/above the high mark, regardless of size
    }

    const double sizeWeight = static_cast<double>(opTrackedBytes) / sizeReferenceBytes;
    const double dtSeconds = std::max(0.0, durationCount<Milliseconds>(sinceLastCheck) / 1000.0);
    const double odds = pressure / (1.0 - pressure);
    const double hazard = std::numbers::ln2 * sizeWeight * odds;
    return 1.0 - std::exp(-hazard * dtSeconds);
}

Date_t lastEvalTimeForTest(OperationContext* opCtx) {
    return getRequestState(opCtx).lastEvalTime();
}
}  // namespace query_memory_load_shedding_detail

bool isOperationQueryMemorySheddingEligible(OperationContext* opCtx) {
    return getOpState(opCtx).isEligible();
}

void markOperationQueryMemorySheddingEligible(OperationContext* opCtx) {
    getOpState(opCtx).markEligible();
    getRequestState(opCtx).markEligible();
}

Status queryMemoryCheckLoadShedding(OperationContext* opCtx) {
    if (!sheddingConfigured()) {
        return Status::OK();
    }

    // Only memory-tracking operations are eligible; never create a tracker here.
    auto* tracker = OperationMemoryUsageTracker::getIfExists(opCtx);
    if (!tracker) {
        return Status::OK();
    }

    RequestShedState& baseline = getRequestState(opCtx);
    auto& processState = getProcessState(opCtx->getServiceContext());
    const PressureSnapshot pressure = samplePressure(processState);

    // Steady-state fast path: below the low mark (or no sample yet) nothing is shed, so skip the
    // eligibility checks, clock read and probability calculation. Mark the dt baseline invalid
    // (Date_t{}) to record that we don't have a dt baseline yet. We'll only shed after the second
    // check that passes this conditional.
    if (!pressure.aboveLowMark()) {
        baseline.setLastEvalTime(Date_t{});
        return Status::OK();
    }

    const int64_t opTrackedBytes = tracker->inUseTrackedMemoryBytes();
    if (!isShedCandidate(opCtx, getOpState(opCtx).isEligible(), opTrackedBytes)) {
        return Status::OK();
    }

    // The operation is now eligible (enabled, memory-tracked, non-exempt, over the low mark, with
    // tracked memory), so try probabilistic shedding.
    const Date_t now = opCtx->getServiceContext()->getFastClockSource()->now();
    if (!rollForShed(pressure, baseline, opTrackedBytes, now, opCtx->getClient()->getPrng())) {
        return Status::OK();
    }

    // The sweep, killOp and other killers act under the ClientLock, so checking the kill status and
    // marking the kill under it makes exactly one of them win.
    {
        ClientLock lk(opCtx->getClient());
        // Return the status the caller's next checkForInterrupt() will see.
        if (const auto killStatus = opCtx->getKillStatus(); killStatus != ErrorCodes::OK) {
            return {killStatus, "Operation was killed before the load-shedding check"};
        }
        // Make the shed sticky via markKilled (like the deadline/killOp paths) so it is one-shot
        // and every later interrupt check agrees, not a transient status a caller could swallow.
        opCtx->markKilled(ErrorCodes::QueryMemoryLimitExceeded);
    }
    if (auto entry = recordShed(processState, opCtx, pressure, opTrackedBytes, false)) {
        logShed(*entry);
    }
    return {
        ErrorCodes::QueryMemoryLimitExceeded,
        "Operation load-shed because the server is under memory pressure. Retry when the server "
        "is less loaded."};
}

namespace {

// True when 'opCtx' is blocked waiting for a read ticket (or a shared lock) and so cannot reach any
// query-execution checkpoint on its own. Queued writers are excluded. We accept a minor race: the
// op can be granted its ticket, take a write lock and begin writing between this check and
// killOperation(), and then be killed with a retryable error after a partial write.
// TODO SERVER-136543: shed queued operations on their own thread while they wait for a ticket, and
// remove this sweep.
bool isQueuedReader(OperationContext* opCtx) {
    const Locker* locker = shard_role_details::getLocker(opCtx);
    if (!locker) {
        return false;
    }
    return locker->getClientState() == Locker::ClientState::kQueuedReader;
}

}  // namespace

// Runs on the monitor thread, so it can't use queryMemoryCheckLoadShedding(), which must run on the
// op's own thread. It reads the op's tracked bytes from CurOp's atomic copy instead of the tracker,
// rolls on the caller's PRNG instead of the op's Client PRNG, and sheds via killOperation() under
// the ClientLock so the op's blocked ticket/lock wait is interrupted.
size_t sweepQueuedOperationsForMemoryPressure(ServiceContext* serviceContext, PseudoRandom& prng) {
    size_t candidates = 0;
    if (!sheddingActive()) {
        return candidates;
    }
    auto& processState = getProcessState(serviceContext);
    const PressureSnapshot pressure = samplePressure(processState);
    if (!pressure.aboveLowMark()) {
        return candidates;
    }
    // Skip the client walk when no reader is queued. This is the same state isQueuedReader()
    // selects, read from Locker's lock-free global counts.
    if (Locker::getGlobalClientStateCounts().queuedReader <= 0) {
        return candidates;
    }

    // Shed ops are logged after the loop to avoid IO while holding locks.
    std::vector<ShedLogParams> logEntries;

    const Date_t now = serviceContext->getFastClockSource()->now();
    for (ServiceContext::LockedClientsCursor cursor(serviceContext);
         Client* client = cursor.next();) {
        ClientLock lk(client);
        OperationContext* opCtx = client->getOperationContext();
        if (!opCtx || opCtx->isKillPending() || opCtx->isKillOpsExempt()) {
            continue;
        }
        // Evaluate only operations that are not executing.
        if (!isQueuedReader(opCtx)) {
            continue;
        }
        // Never touch the op's QueryLifespan slot from this thread; see RequestShedState.
        RequestShedState& opState = getRequestState(opCtx);
        // Tracked bytes as last published to CurOp (atomic; updated by the op's own thread each
        // time its trackers cross a reporting chunk boundary).
        const int64_t opTrackedBytes = CurOp::get(opCtx)->getInUseTrackedMemoryBytes();
        if (!isShedCandidate(opCtx, opState.isEligible(), opTrackedBytes)) {
            continue;
        }
        ++candidates;
        // The op is eligible, so give it a chance at probabilistic shedding.
        if (!rollForShed(pressure, opState, opTrackedBytes, now, prng)) {
            continue;
        }
        // The random roll was positive, so shed the query.
        serviceContext->killOperation(lk, opCtx, ErrorCodes::QueryMemoryLimitExceeded);
        if (auto entry = recordShed(processState, opCtx, pressure, opTrackedBytes, true)) {
            logEntries.push_back(std::move(*entry));
        }
    }
    for (const auto& entry : logEntries) {
        logShed(entry);
    }
    return candidates;
}

bool queryMemoryShouldEvaluateIdleQueries(ServiceContext* serviceContext) {
    if (!sheddingActive()) {
        return false;
    }
    return samplePressure(getProcessState(serviceContext)).aboveLowMark();
}

IdleQueryShedDecision queryMemoryShouldShedIdleQuery(OperationContext* opCtx,
                                                     int64_t trackedBytes) {
    auto& processState = getProcessState(opCtx->getServiceContext());
    const PressureSnapshot pressure = samplePressure(processState);
    // Initialize a non-shedding decision, used in the early-exit cases below.
    IdleQueryShedDecision decision{/*shed=*/false, pressure.rssBytes, pressure.memLimitBytes};

    // shedProbability() is already zero in these cases, but the always-shed test failpoint
    // bypasses it, so check explicitly to limit forced sheds to cases that could really shed.
    if (!sheddingConfigured() || !pressure.aboveLowMark() || trackedBytes <= 0) {
        return decision;
    }

    // Check the operation's shedding eligibility. The interrupt path's write-intent exemption is
    // handled by the idle-cursor sweep, which skips cursors opened in a multi-document transaction.
    LoadSheddingOpState& opState = getOpState(opCtx);
    if (!opState.isEligible()) {
        return decision;
    }

    // Make a probabilistic shedding decision.
    const Date_t now = opCtx->getServiceContext()->getFastClockSource()->now();
    if (!rollForShed(pressure, opState, trackedBytes, now, opCtx->getClient()->getPrng())) {
        return decision;
    }

    // The operation will be shed. Do the necessary book-keeping.
    decision.shed = true;
    processState.operationsShed->fetchAndAdd(1);
    operationsShedCounter().add(1);
    processState.bytesShed->fetchAndAdd(trackedBytes);
    bytesShedCounter().add(trackedBytes);
    processState.idleShed->cursors.fetchAndAdd(1);
    idleCursorsShedCounter().add(1);
    processState.idleShed->bytes.fetchAndAdd(trackedBytes);
    idleCursorBytesShedCounter().add(trackedBytes);
    return decision;
}

boost::optional<Milliseconds> queryMemoryIdleQuerySheddingInterval() {
    if (!sheddingActive()) {
        return boost::none;
    }
    return idleShedInterval();
}

void appendQueryMemoryLoadSheddingStats(ServiceContext* serviceContext, BSONObjBuilder& b) {
    if (!loadSheddingSupportedOnThisProcess()) {
        return;
    }
    bool active;
    Milliseconds activeTime;
    {
        auto& holder = getMonitorHolder(serviceContext);
        std::lock_guard lk(holder.mutex);
        active = holder.activeSince.has_value();
        activeTime = holder.completedActiveTime;
        if (active) {
            activeTime += currentActiveTime(serviceContext, holder);
        }
    }
    auto& processState = getProcessState(serviceContext);
    BSONObjBuilder sub(b.subobjStart("loadShedding"));
    sub.append("active", active);
    // The RSS sample and water marks are only meaningful while the monitor runs. After setting
    // lowMark = -1, there is a brief window when the monitor is not yet stopped and 'active' is
    // true, so check both to avoid reporting a bogus negative lowMarkBytes in that window.
    const int32_t lowPct = gQueryMemoryLoadSheddingLowMarkPercent.loadRelaxed();
    if (active && lowPct >= 0) {
        const int64_t memLimit = processState.memLimitBytes.loadRelaxed();
        const int32_t highPct = gQueryMemoryLoadSheddingHighMarkPercent.loadRelaxed();
        const int64_t rss = processState.rssBytes.loadRelaxed();
        sub.appendNumber("currentUsageBytes", static_cast<long long>(rss < 0 ? 0 : rss));
        sub.appendNumber("lowMarkBytes", static_cast<long long>(memLimit * lowPct / 100));
        sub.appendNumber("highMarkBytes", static_cast<long long>(memLimit * highPct / 100));
        sub.appendNumber("memLimitBytes", static_cast<long long>(memLimit));
    }
    // Cumulative counters are always reported so consumers see no gaps across enable/disable.
    sub.appendNumber("activeMillis", durationCount<Milliseconds>(activeTime));
    sub.appendNumber("operationsShed", processState.operationsShed->loadRelaxed());
    sub.appendNumber("bytesShed", processState.bytesShed->loadRelaxed());
    sub.appendNumber("idleCursorsShed", processState.idleShed->cursors.loadRelaxed());
    sub.appendNumber("idleCursorBytesShed", processState.idleShed->bytes.loadRelaxed());
}

namespace {

// Requires holder.mutex.
void startMonitorLocked(ServiceContext* serviceContext,
                        QueryMemoryRssMonitorHolder& holder,
                        bool ignoreWhenNoPeriodicRunner) {
    if (holder.anchor) {
        return;
    }
    auto runner = serviceContext->getPeriodicRunner();
    if (!runner) {
        // A missing runner while enabled is a startup-ordering bug (see
        // startQueryMemoryRssMonitor's header).
        tassert(13033301,
                "query-memory RSS monitor requested with load shedding enabled but no "
                "PeriodicRunner is available",
                ignoreWhenNoPeriodicRunner);
        return;
    }
    // Publish a fresh sample immediately so a (re)enable does not evaluate against a stale or
    // absent signal before the first periodic tick.
    publishRssSample(serviceContext);
    // Define and start the monitor job.
    PeriodicRunner::PeriodicJob job(
        "queryMemoryRssMonitor",
        [](Client* client) {
            if (!sheddingConfigured()) {
                return;
            }
            publishRssSample(client->getServiceContext());
            sweepQueuedOperationsForMemoryPressure(client->getServiceContext(), client->getPrng());
        },
        Milliseconds(gQueryMemoryRssMonitorIntervalMillis.load()),
        /*isKillableByStepdown=*/false);
    holder.anchor = std::make_shared<PeriodicJobAnchor>(runner->makeJob(std::move(job)));
    holder.anchor->start();
    holder.activeSince = serviceContext->getFastClockSource()->now();
}

// Requires holder.mutex. Holds it across anchor->stop() so the rssBytes reset cannot erase a sample
// a concurrent start publishes. The job never takes the mutex, so this cannot deadlock. Trade-off:
// serverStatus takes the same mutex and can wait one sampler tick during a runtime disable.
void stopMonitorLocked(ServiceContext* serviceContext, QueryMemoryRssMonitorHolder& holder) {
    auto anchor = std::exchange(holder.anchor, nullptr);
    if (holder.activeSince) {
        holder.completedActiveTime += currentActiveTime(serviceContext, holder);
        holder.activeSince = boost::none;
    }
    if (anchor) {
        anchor->stop();
    }
    // Must follow stop(): the sampler may publish until it has quiesced. Clearing avoids shedding
    // on a stale reading after a re-enable.
    getProcessState(serviceContext).rssBytes.store(-1);
}

// Requires holder.mutex. Matches the monitor to the stored config.
void reconcileMonitorLocked(ServiceContext* serviceContext,
                            QueryMemoryRssMonitorHolder& holder,
                            bool ignoreWhenNoPeriodicRunner) {
    if (sheddingActive()) {
        startMonitorLocked(serviceContext, holder, ignoreWhenNoPeriodicRunner);
    } else if (holder.anchor) {
        stopMonitorLocked(serviceContext, holder);
    }
}

// Serializes every water-mark update, so the low < high check, the store and the monitor
// reconcile are atomic across concurrent setParameter calls. Lock order: this, then holder.mutex.
std::mutex gWaterMarkMutex;

Status setWaterMark(bool isLow, std::int32_t newValue) {
    // -1 disables the feature, which only the low mark can express.
    if (newValue < (isLow ? -1 : 0) || newValue > 100) {
        return {ErrorCodes::BadValue,
                str::stream() << (isLow ? "queryMemoryLoadSheddingLowMarkPercent"
                                        : "queryMemoryLoadSheddingHighMarkPercent")
                              << " is out of range: " << newValue};
    }
    std::lock_guard lk(gWaterMarkMutex);
    const std::int32_t low = isLow ? newValue : gQueryMemoryLoadSheddingLowMarkPercent.load();
    const std::int32_t high = isLow ? gQueryMemoryLoadSheddingHighMarkPercent.load() : newValue;
    // low = -1 disables the feature, so there is no relationship to enforce.
    if (low >= 0 && low >= high) {
        return {ErrorCodes::BadValue,
                str::stream() << "queryMemoryLoadSheddingLowMarkPercent (" << low
                              << ") must be less than queryMemoryLoadSheddingHighMarkPercent ("
                              << high << ") when load shedding is enabled"};
    }
    (isLow ? gQueryMemoryLoadSheddingLowMarkPercent : gQueryMemoryLoadSheddingHighMarkPercent)
        .store(newValue);
    if (!isLow || !loadSheddingSupportedOnThisProcess()) {
        return Status::OK();
    }
    // No client during startup-config application. The monitor is then started by the explicit
    // mongod startup call, once the PeriodicRunner exists.
    if (auto client = Client::getCurrent()) {
        auto* serviceContext = client->getServiceContext();
        auto& holder = getMonitorHolder(serviceContext);
        std::lock_guard holderLk(holder.mutex);
        reconcileMonitorLocked(serviceContext, holder, /*ignoreWhenNoPeriodicRunner=*/true);
    }
    return Status::OK();
}

}  // namespace

Status setQueryMemoryLoadSheddingLowMark(std::int32_t newValue) {
    return setWaterMark(/*isLow=*/true, newValue);
}

Status setQueryMemoryLoadSheddingHighMark(std::int32_t newValue) {
    return setWaterMark(/*isLow=*/false, newValue);
}

namespace {
Status setMarkFromElement(const BSONElement& e, Status (*setter)(std::int32_t)) {
    std::int32_t value;
    if (auto status = e.tryCoerce(&value); !status.isOK()) {
        return status;
    }
    return setter(value);
}

Status setMarkFromString(std::string_view str, Status (*setter)(std::int32_t)) {
    auto swValue = coerceFromString<std::int32_t>(str);
    return swValue.isOK() ? setter(swValue.getValue()) : swValue.getStatus();
}
}  // namespace

void QueryMemoryLoadSheddingLowMarkParameter::append(OperationContext*,
                                                     BSONObjBuilder* b,
                                                     std::string_view name) {
    b->append(name, gQueryMemoryLoadSheddingLowMarkPercent.load());
}

Status QueryMemoryLoadSheddingLowMarkParameter::set(const BSONElement& e) {
    return setMarkFromElement(e, setQueryMemoryLoadSheddingLowMark);
}

Status QueryMemoryLoadSheddingLowMarkParameter::setFromString(std::string_view str) {
    return setMarkFromString(str, setQueryMemoryLoadSheddingLowMark);
}

void QueryMemoryLoadSheddingHighMarkParameter::append(OperationContext*,
                                                      BSONObjBuilder* b,
                                                      std::string_view name) {
    b->append(name, gQueryMemoryLoadSheddingHighMarkPercent.load());
}

Status QueryMemoryLoadSheddingHighMarkParameter::set(const BSONElement& e) {
    return setMarkFromElement(e, setQueryMemoryLoadSheddingHighMark);
}

Status QueryMemoryLoadSheddingHighMarkParameter::setFromString(std::string_view str) {
    return setMarkFromString(str, setQueryMemoryLoadSheddingHighMark);
}

void startQueryMemoryRssMonitor(ServiceContext* serviceContext, bool ignoreWhenNoPeriodicRunner) {
    // Only run the sampler while enabled on a data-bearing process, so no thread exists when the
    // feature is off (the default) or on a pure router.
    auto& holder = getMonitorHolder(serviceContext);
    std::lock_guard lk(holder.mutex);
    if (!sheddingActive()) {
        return;
    }
    startMonitorLocked(serviceContext, holder, ignoreWhenNoPeriodicRunner);
}

void stopQueryMemoryRssMonitor(ServiceContext* serviceContext) {
    auto& holder = getMonitorHolder(serviceContext);
    std::lock_guard lk(holder.mutex);
    stopMonitorLocked(serviceContext, holder);
}

}  // namespace mongo
