// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/base/status.h"
#include "mongo/base/status_with.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/client/mongo_uri.h"
#include "mongo/client/replica_set_monitor_stats.h"
#include "mongo/client/sdam/election_id_set_version_pair.h"
#include "mongo/client/sdam/sdam.h"
#include "mongo/client/sdam/sdam_configuration.h"
#include "mongo/client/sdam/sdam_datatypes.h"
#include "mongo/client/sdam/topology_listener.h"
#include "mongo/executor/task_executor.h"
#include "mongo/logv2/log_severity.h"
#include "mongo/logv2/log_severity_suppressor.h"
#include "mongo/rpc/topology_version_gen.h"
#include "mongo/stdx/unordered_map.h"
#include "mongo/util/concurrency/with_lock.h"
#include "mongo/util/duration.h"
#include "mongo/util/modules.h"
#include "mongo/util/net/hostandport.h"
#include "mongo/util/time_support.h"

#include <memory>
#include <mutex>

#include <boost/move/utility_core.hpp>
#include <boost/optional/optional.hpp>

namespace mongo::sdam {

/**
 * The result of validating a hello response as soon as it is received. `status` is OK iff the
 * response is a successful hello reply that passes parseSdamHelloReply(). `topologyVersion` is
 * read leniently from error replies, which may carry one.
 *
 * Exposed for testing.
 */
struct [[MONGO_MOD_FILE_PRIVATE]] ParsedHelloResponse {
    Status status;
    boost::optional<TopologyVersion> topologyVersion;
};

[[MONGO_MOD_FILE_PRIVATE]] ParsedHelloResponse parseHelloResponse(
    const executor::RemoteCommandResponse& response);

class SingleServerDiscoveryMonitor
    : public std::enable_shared_from_this<SingleServerDiscoveryMonitor> {
public:
    explicit SingleServerDiscoveryMonitor(const MongoURI& setUri,
                                          const HostAndPort& host,
                                          boost::optional<TopologyVersion> topologyVersion,
                                          const SdamConfiguration& sdamConfig,
                                          TopologyEventsPublisherPtr eventListener,
                                          std::shared_ptr<executor::TaskExecutor> executor,
                                          std::shared_ptr<ReplicaSetMonitorStats> stats);

    void init();
    void shutdown();

    /**
     * Request an immediate check. The server will be checked immediately if we haven't completed
     * a hello less than SdamConfiguration::kMinHeartbeatFrequency ago. Otherwise,
     * we schedule a check that runs after SdamConfiguration::kMinHeartbeatFrequency since
     * the last hello.
     */
    void requestImmediateCheck();
    void disableExpeditedChecking();

    /**
     * Calculates the timing of the next Hello request when moving to expedited mode. Returns
     * boost::none if the existing schedule should be maintained.
     */
    static boost::optional<Milliseconds> calculateExpeditedDelayUntilNextCheck(
        const boost::optional<Milliseconds>& maybeTimeSinceLastCheck,
        const Milliseconds& expeditedRefreshPeriod,
        const Milliseconds& previousRefreshPeriod);

    /**
     * Sent in the initial hello request when using the streamable exhaust protocol. The max
     * duration a server should wait for a significant topology change before sending a response.
     */
    static constexpr Milliseconds kMaxAwaitTime = Milliseconds(10000);

private:
    void _scheduleNextHello(WithLock, Milliseconds delay);
    void _rescheduleNextHello(WithLock, Milliseconds delay);
    void _doRemoteCommand();

    /**
     * Uses the awaitable hello protocol with the exhaust bit set. Attaches _topologyVersion and
     * kMaxAwaitTimeMS to the request.
     */
    StatusWith<executor::TaskExecutor::CallbackHandle> _scheduleStreamableHello();

    /**
     * Uses the old hello protocol. Does not attach _topologyVersion or kMaxAwaitTimeMS to the
     * request.
     */
    StatusWith<executor::TaskExecutor::CallbackHandle> _scheduleSingleHello();

    enum class HelloMode { kSingle, kStreamable };

    /**
     * Handles a hello response from either protocol: updates the monitor's state, schedules the
     * next check, then reports success or failure to the listener.
     */
    void _processHelloResponse(const executor::RemoteCommandResponse& response,
                               uint64_t generation,
                               HelloMode mode);
    void _onHelloSuccess(BSONObj bson);
    void _onHelloFailure(const Status& status, BSONObj bson);

    Milliseconds _overrideRefreshPeriod(Milliseconds original);
    Milliseconds _currentRefreshPeriod(WithLock, bool scheduleImmediately);
    void _cancelOutstandingRequest(WithLock);

    boost::optional<Milliseconds> _timeSinceLastCheck() const;

    static constexpr auto kLogLevel = logv2::LogSeverity::Log().toInt();

    // Rate-limits the "RSM received error response" log to once per second, falling back to
    // Debug(2) within the same period.
    logv2::SeveritySuppressor _rsmErrorLogSeverity{
        Seconds{1}, logv2::LogSeverity::Log(), logv2::LogSeverity::Debug(2)};

    const HostAndPort _host;
    const std::shared_ptr<ReplicaSetMonitorStats> _stats;

    std::mutex _mutex;
    boost::optional<TopologyVersion> _topologyVersion;
    TopologyEventsPublisherPtr _eventListener;
    std::shared_ptr<executor::TaskExecutor> _executor;
    Milliseconds _heartbeatFrequency;
    Milliseconds _connectTimeout;

    boost::optional<Date_t> _lastHelloAt;
    bool _helloOutstanding = false;
    // Incremented per hello request so that responses from a superseded request are ignored.
    uint64_t _helloGeneration = 0;
    bool _isExpedited;
    executor::TaskExecutor::CallbackHandle _nextHelloHandle;
    executor::TaskExecutor::CallbackHandle _remoteCommandHandle;

    bool _isShutdown;
    MongoURI _setUri;
};
using SingleServerDiscoveryMonitorPtr = std::shared_ptr<SingleServerDiscoveryMonitor>;


class ServerDiscoveryMonitor : public TopologyListener {
public:
    ServerDiscoveryMonitor(const MongoURI& setUri,
                           const SdamConfiguration& sdamConfiguration,
                           TopologyEventsPublisherPtr eventsPublisher,
                           TopologyDescriptionPtr initialTopologyDescription,
                           std::shared_ptr<ReplicaSetMonitorStats> stats,
                           std::shared_ptr<executor::TaskExecutor> executor = nullptr);

    ~ServerDiscoveryMonitor() override {}

    void shutdown();

    /** Requests an immediate check of each member in the replica set. */
    void requestImmediateCheck();

    /** Adds/Removes Single Monitors based on the current topology membership. */
    void onTopologyDescriptionChangedEvent(TopologyDescriptionPtr previousDescription,
                                           TopologyDescriptionPtr newDescription) override;

    void disableExpeditedChecking();

private:
    /**
     * If the provided executor exists, uses that one (for testing). Otherwise creates a new one.
     */
    std::shared_ptr<executor::TaskExecutor> _setupExecutor(
        const std::shared_ptr<executor::TaskExecutor>& executor);
    void _disableExpeditedChecking(WithLock);

    static constexpr auto kLogLevel = logv2::LogSeverity::Log().toInt();

    const std::shared_ptr<ReplicaSetMonitorStats> _stats;

    std::mutex _mutex;
    SdamConfiguration _sdamConfiguration;
    TopologyEventsPublisherPtr _eventPublisher;
    std::shared_ptr<executor::TaskExecutor> _executor;
    stdx::unordered_map<HostAndPort, SingleServerDiscoveryMonitorPtr> _singleMonitors;
    bool _isShutdown;
    MongoURI _setUri;
};
using ServerDiscoveryMonitorPtr = std::shared_ptr<ServerDiscoveryMonitor>;
}  // namespace mongo::sdam
