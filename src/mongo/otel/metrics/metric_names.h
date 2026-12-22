// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0
#pragma once

#include "mongo/util/modules.h"

#include <string_view>

[[MONGO_MOD_PUBLIC]];

namespace mongo {
// Forward declarations needed for DynamicMetricNameMaker to declare Passkey friends
class DiskMetrics;
class ObservableMutexMetrics;
class SystemMountMetrics;
class WiredTigerMetrics;

// Forward declarations needed for MetricName to declare Passkey friends.
namespace disagg {
class MetricNameMaker;
}
namespace otel::metrics {
class MetricNameMaker;
class DynamicMetricNameMaker;
class DynamicMetricNameTestPasskeyMaker;

/** Helper to implement the passkey idiom. */
template <typename T>
class [[MONGO_MOD_PUBLIC]] Passkey {
private:
    friend T;
    constexpr Passkey() = default;
};

/** Wrapper class around a string to ensure `MetricName`s are only constructed in certain places. */
class [[MONGO_MOD_PUBLIC]] MetricName {
public:
    /**
     * Note that this can only be constructed by code allowed to access the passkey. N&O must have
     * ownership of the files defining and instantiating the Passkey types. Additional Passkey types
     * are meant to facilitate cases where the metric names should not be visible outside some
     * module, in order to prevent leaking information related to that module.
     */
    constexpr MetricName(std::string_view name, Passkey<MetricNameMaker>) : _name(name) {}
    constexpr MetricName(std::string_view name, Passkey<disagg::MetricNameMaker>) : _name(name) {}
    constexpr std::string_view getName() const {
        return _name;
    }

    constexpr bool operator==(const MetricName& other) const {
        return getName() == other.getName();
    }

private:
    std::string_view _name;
};

/** Helper to create MetricName instances. */
class [[MONGO_MOD_FILE_PRIVATE]] MetricNameMaker {
public:
    static constexpr MetricName make(std::string_view name) {
        return MetricName(name, Passkey<MetricNameMaker>{});
    }  // namespace otel::metrics
};  // namespace mongo

/**
 * Helper to create MetricName instances with runtime-constructed names (e.g. names that embed
 * device names or mount paths discovered at startup). Requires N&O review since dynamic names
 * cannot be audited at compile time.
 */
class [[MONGO_MOD_PUBLIC]] DynamicMetricNameMaker {
public:
    /**
     * Classes that need to create dynamic metric names should be added as a
     * friend to the Passkey.
     */
    class Passkey {
        friend ::mongo::DiskMetrics;
        friend ::mongo::ObservableMutexMetrics;
        friend ::mongo::SystemMountMetrics;
        friend ::mongo::WiredTigerMetrics;
        // This allows us to create dynamic metric names in tests
        friend ::mongo::otel::metrics::DynamicMetricNameTestPasskeyMaker;
        constexpr Passkey() = default;
    };

    static MetricName make(std::string_view name, Passkey passkey) {
        return MetricNameMaker::make(name);
    }
};

/**
 * Central registry of OpenTelemetry metric names used in the server. When adding a new metric to
 * the server, please add an entry to MetricNames grouped with related metrics.
 *
 * This ensures that the N&O team has full ownership over new OTel metrics in the server for
 * centralized collaboration with downstream OTel consumers. OTel metrics are stored in time-series
 * DBs by the SRE team, and a sudden increase in metrics will result in operational costs ballooning
 * for the SRE team, which is why N&O owns this registry.
 */
class MetricNames {
public:
    // Networking & Observability Team Metrics
    static constexpr MetricName kReplicationPrimaryTcpCongestionWindowSize =
        MetricNameMaker::make("mongodb.network.repl.source.tcp_congestion_window_size");
    static constexpr MetricName kReplicationPrimarySendQueueSize =
        MetricNameMaker::make("mongodb.network.repl.source.send_queue_size");
    static constexpr MetricName kReplicationPrimarySendQueueBytes =
        MetricNameMaker::make("mongodb.network.repl.source.send_queue");
    static constexpr MetricName kReplicationPrimaryPeerEstablishedTime =
        MetricNameMaker::make("mongodb.network.repl.source.connection_established_time");
    static constexpr MetricName kReplicationPrimaryLogicalBytesOut =
        MetricNameMaker::make("mongodb.network.repl.source.bytes_out");
    static constexpr MetricName kReplicationPrimaryPhysicalBytesOut =
        MetricNameMaker::make("mongodb.network.repl.source.physical_bytes_out");
    static constexpr MetricName kReplicationSecondaryReceiveQueueBytes =
        MetricNameMaker::make("mongodb.network.repl.secondary.receive_queue");
    static constexpr MetricName kReplicationSecondaryReceiveQueueSize =
        MetricNameMaker::make("mongodb.network.repl.secondary.receive_queue_size");
    static constexpr MetricName kReplicationCollectErrors =
        MetricNameMaker::make("mongodb.network.repl.collect_errors");
    static constexpr MetricName kReplicationSecondaryTcpCongestionWindowSize =
        MetricNameMaker::make("mongodb.network.repl.secondary.tcp_congestion_window_size");
    static constexpr MetricName kReplicationSecondaryLogicalBytesIn =
        MetricNameMaker::make("mongodb.network.repl.secondary.bytes_in");
    static constexpr MetricName kReplicationSecondaryPhysicalBytesIn =
        MetricNameMaker::make("mongodb.network.repl.secondary.physical_bytes_in");
    static constexpr MetricName kNetworkIngressBytesIn =
        MetricNameMaker::make("mongodb.serverStatus.network.bytesIn");
    static constexpr MetricName kNetworkIngressBytesOut =
        MetricNameMaker::make("mongodb.serverStatus.network.bytesOut");
    static constexpr MetricName kNetworkIngressPhysicalBytesIn =
        MetricNameMaker::make("mongodb.network.ingress.physical_bytes_in");
    static constexpr MetricName kNetworkIngressPhysicalBytesOut =
        MetricNameMaker::make("mongodb.network.ingress.physical_bytes_out");
    static constexpr MetricName kNetworkIngressNumRequests =
        MetricNameMaker::make("mongodb.serverStatus.network.numRequests");
    static constexpr MetricName kNetworkEgressBytesIn =
        MetricNameMaker::make("mongodb.serverStatus.network.egress.bytesIn");
    static constexpr MetricName kNetworkEgressBytesOut =
        MetricNameMaker::make("mongodb.serverStatus.network.egress.bytesOut");
    static constexpr MetricName kNetworkEgressPhysicalBytesIn =
        MetricNameMaker::make("mongodb.network.egress.physical_bytes_in");
    static constexpr MetricName kNetworkEgressPhysicalBytesOut =
        MetricNameMaker::make("mongodb.network.egress.physical_bytes_out");
    static constexpr MetricName kNetworkEgressNumRequests =
        MetricNameMaker::make("mongodb.serverStatus.network.egress.numRequests");
    static constexpr MetricName kNetworkEgressConnectionsCreated =
        MetricNameMaker::make("mongodb.network.egress.connections_created");
    static constexpr MetricName kNetworkEgressOperationsPerConnection =
        MetricNameMaker::make("mongodb.network.egress.operations_per_connection");
    static constexpr MetricName kNetworkEgressConnectionsClosed =
        MetricNameMaker::make("mongodb.network.egress.connections_closed");
    static constexpr MetricName kNetworkEgressConnectionAttemptsAfterCancellation =
        MetricNameMaker::make("mongodb.network.egress.connection_attempts_after_cancellation");
    static constexpr MetricName kNetworkEgressKillOperationsLatency =
        MetricNameMaker::make("mongodb.network.egress.kill_operations_latency");
    static constexpr MetricName kNetworkEgressResolutionOperations =
        MetricNameMaker::make("mongodb.network.egress.resolution_operations");
    static constexpr MetricName kNetworkEgressSSLOperations =
        MetricNameMaker::make("mongodb.network.egress.ssl_operations");
    static constexpr MetricName kNetworkEgressTaskExecutorPoolSize =
        MetricNameMaker::make("mongodb.network.egress.task_executor_pool_size");
    static constexpr MetricName kNetworkCompressionIngressCompressorBytesIn = MetricNameMaker::make(
        "mongodb.serverStatus.network.compression.ingress.compressor.bytesIn");
    static constexpr MetricName kNetworkCompressionIngressCompressorBytesOut =
        MetricNameMaker::make(
            "mongodb.serverStatus.network.compression.ingress.compressor.bytesOut");
    static constexpr MetricName kNetworkCompressionIngressDecompressorBytesIn =
        MetricNameMaker::make(
            "mongodb.serverStatus.network.compression.ingress.decompressor.bytesIn");
    static constexpr MetricName kNetworkCompressionIngressDecompressorBytesOut =
        MetricNameMaker::make(
            "mongodb.serverStatus.network.compression.ingress.decompressor.bytesOut");
    static constexpr MetricName kNetworkCompressionEgressCompressorBytesIn =
        MetricNameMaker::make("mongodb.serverStatus.network.compression.egress.compressor.bytesIn");
    static constexpr MetricName kNetworkCompressionEgressCompressorBytesOut = MetricNameMaker::make(
        "mongodb.serverStatus.network.compression.egress.compressor.bytesOut");
    static constexpr MetricName kNetworkCompressionEgressDecompressorBytesIn =
        MetricNameMaker::make(
            "mongodb.serverStatus.network.compression.egress.decompressor.bytesIn");
    static constexpr MetricName kNetworkCompressionEgressDecompressorBytesOut =
        MetricNameMaker::make(
            "mongodb.serverStatus.network.compression.egress.decompressor.bytesOut");
    static constexpr MetricName kNetworkNumSlowDNSOperations =
        MetricNameMaker::make("mongodb.serverStatus.network.numSlowDNSOperations");
    static constexpr MetricName kNetworkNumSlowSSLOperations =
        MetricNameMaker::make("mongodb.serverStatus.network.numSlowSSLOperations");
    static constexpr MetricName kNetworkRpcLocalLatency =
        MetricNameMaker::make("mongodb.network.rpc.local_latency");
    static constexpr MetricName kPrometheusFileExporterWrites =
        MetricNameMaker::make("mongodb.metrics.prometheus_file_exporter.writes");
    static constexpr MetricName kPrometheusFileExporterWritesFailed =
        MetricNameMaker::make("mongodb.metrics.prometheus_file_exporter.failed_writes");
    static constexpr MetricName kPrometheusFileExporterWritesSkipped =
        MetricNameMaker::make("mongodb.metrics.prometheus_file_exporter.skipped_writes");
    static constexpr MetricName kPrometheusFileExporterWriteDuration =
        MetricNameMaker::make("mongodb.metrics.prometheus_file_exporter.write_duration");
    static constexpr MetricName kPrometheusFileExporterWriteSize =
        MetricNameMaker::make("mongodb.metrics.prometheus_file_exporter.write_size");
    static constexpr MetricName kIngressTLSHandshakeLatency =
        MetricNameMaker::make("mongodb.network.ingress_tls_handshake_latency");
    static constexpr MetricName kIngressHelloLatency =
        MetricNameMaker::make("mongodb.network.ingress_hello_latency");
    static constexpr MetricName kIngressAuthLatency =
        MetricNameMaker::make("mongodb.network.ingress_auth_latency");
    static constexpr MetricName kNetworkConnectionHandoffsSucceeded =
        MetricNameMaker::make("mongodb.network.handoff.succeeded");
    static constexpr MetricName kNetworkConnectionHandoffsFailed =
        MetricNameMaker::make("mongodb.network.handoff.failed");
    static constexpr MetricName kHandoffListenerProcessingTime =
        MetricNameMaker::make("mongodb.network.handoff.listener_processing.time_micros");
    static constexpr MetricName kHandoffListenerProcessingLatency =
        MetricNameMaker::make("mongodb.network.handoff.listener_processing.latency_micros");
    static constexpr MetricName kConnectionsCurrent =
        MetricNameMaker::make("mongodb.serverStatus.connections.current");
    static constexpr MetricName kConnectionsAvailable =
        MetricNameMaker::make("mongodb.serverStatus.connections.available");
    static constexpr MetricName kConnectionsTotalCreated =
        MetricNameMaker::make("mongodb.serverStatus.connections.totalCreated");
    static constexpr MetricName kConnectionsRejected =
        MetricNameMaker::make("mongodb.serverStatus.connections.rejected");
    static constexpr MetricName kConnectionsActive =
        MetricNameMaker::make("mongodb.serverStatus.connections.active");
    static constexpr MetricName kConnectionsBackpressureVersionsCurrent =
        MetricNameMaker::make("mongodb.serverStatus.connections.backpressureVersions.current");
    static constexpr MetricName kConnectionsBackpressureVersionsTotal =
        MetricNameMaker::make("mongodb.serverStatus.connections.backpressureVersions.total");
    static constexpr MetricName kMongoDBBuildInfo = MetricNameMaker::make("mongodb.build.info");

    // WiredTiger metrics
    static constexpr MetricName kConcurrentTransactionsReadAvailable = MetricNameMaker::make(
        "mongodb.serverStatus.wiredTiger.concurrentTransactions.read.available");
    static constexpr MetricName kConcurrentTransactionsWriteAvailable = MetricNameMaker::make(
        "mongodb.serverStatus.wiredTiger.concurrentTransactions.write.available");
    // Keeping these scoped to serverStatus for consistency with every other metric avoids
    // confusion.
    static constexpr MetricName kWiredTigerCollectErrors =
        MetricNameMaker::make("mongodb.serverStatus.wiredTiger.collectErrors");
    static constexpr MetricName kWiredTigerEngineNotReadyErrors =
        MetricNameMaker::make("mongodb.serverStatus.wiredTiger.engineNotReadyErrors");
    static constexpr MetricName kTicketingSystemCollectErrors =
        MetricNameMaker::make("mongodb.serverStatus.wiredTiger.ticketingSystem.collectErrors");

    // Ingress Request Rate Limiter (Admission Control) Metrics. These mirror the fields that
    // RateLimiter::appendStats() historically reported under
    static constexpr MetricName kIngressRequestRateLimiterAttemptedAdmissions =
        MetricNameMaker::make(
            "mongodb.serverStatus.network.ingressRequestRateLimiter.attemptedAdmissions");
    static constexpr MetricName kIngressRequestRateLimiterSuccessfulAdmissions =
        MetricNameMaker::make(
            "mongodb.serverStatus.network.ingressRequestRateLimiter.successfulAdmissions");
    static constexpr MetricName kIngressRequestRateLimiterRejectedAdmissions =
        MetricNameMaker::make(
            "mongodb.serverStatus.network.ingressRequestRateLimiter.rejectedAdmissions");
    static constexpr MetricName kIngressRequestRateLimiterExemptedAdmissions =
        MetricNameMaker::make(
            "mongodb.serverStatus.network.ingressRequestRateLimiter.exemptedAdmissions");
    static constexpr MetricName kIngressRequestRateLimiterAddedToQueue = MetricNameMaker::make(
        "mongodb.serverStatus.network.ingressRequestRateLimiter.addedToQueue");
    static constexpr MetricName kIngressRequestRateLimiterRemovedFromQueue = MetricNameMaker::make(
        "mongodb.serverStatus.network.ingressRequestRateLimiter.removedFromQueue");
    static constexpr MetricName kIngressRequestRateLimiterInterruptedInQueue =
        MetricNameMaker::make(
            "mongodb.serverStatus.network.ingressRequestRateLimiter.interruptedInQueue");
    static constexpr MetricName kIngressRequestRateLimiterTokensAcquired = MetricNameMaker::make(
        "mongodb.serverStatus.network.ingressRequestRateLimiter.tokensAcquired");
    static constexpr MetricName kIngressRequestRateLimiterCurrentQueueDepth = MetricNameMaker::make(
        "mongodb.serverStatus.network.ingressRequestRateLimiter.currentQueueDepth");
    static constexpr MetricName kIngressRequestRateLimiterTotalAvailableTokens =
        MetricNameMaker::make(
            "mongodb.serverStatus.network.ingressRequestRateLimiter.totalAvailableTokens");
    static constexpr MetricName kIngressRequestRateLimiterAverageTimeQueuedMicros =
        MetricNameMaker::make(
            "mongodb.serverStatus.network.ingressRequestRateLimiter.averageTimeQueuedMicros");
    static constexpr MetricName kIngressRequestRateLimiterTimeQueuedMicros = MetricNameMaker::make(
        "mongodb.serverStatus.network.ingressRequestRateLimiter.timeQueuedMicros");

    // OpenTelemetry Tracing Sampler Metrics
    static constexpr MetricName kOtelTracingSamplerInternalSpanRateLimiterSuccessfulAdmissions =
        MetricNameMaker::make(
            "serverStatus.otelTracingSampler.internalSpans.rateLimiter.successfulAdmissions");
    static constexpr MetricName kOtelTracingSamplerInternalSpanRateLimiterRejectedAdmissions =
        MetricNameMaker::make(
            "serverStatus.otelTracingSampler.internalSpans.rateLimiter.rejectedAdmissions");
    static constexpr MetricName kOtelTracingSamplerExternalSpanRateLimiterSuccessfulAdmissions =
        MetricNameMaker::make(
            "serverStatus.otelTracingSampler.externalSpan.rateLimiter.successfulAdmissions");
    static constexpr MetricName kOtelTracingSamplerExternalSpanRateLimiterRejectedAdmissions =
        MetricNameMaker::make(
            "serverStatus.otelTracingSampler.externalSpan.rateLimiter.rejectedAdmissions");

    // Egress Response Rate Limiter (Admission Control) Metrics. These mirror the fields that
    // RateLimiter::appendStats() reports under serverStatus.network.egressResponseRateLimiter.
    static constexpr MetricName kEgressResponseRateLimiterAttemptedAdmissions =
        MetricNameMaker::make(
            "mongodb.serverStatus.network.egressResponseRateLimiter.attemptedAdmissions");
    static constexpr MetricName kEgressResponseRateLimiterSuccessfulAdmissions =
        MetricNameMaker::make(
            "mongodb.serverStatus.network.egressResponseRateLimiter.successfulAdmissions");
    static constexpr MetricName kEgressResponseRateLimiterRejectedAdmissions =
        MetricNameMaker::make(
            "mongodb.serverStatus.network.egressResponseRateLimiter.rejectedAdmissions");
    static constexpr MetricName kEgressResponseRateLimiterExemptedAdmissions =
        MetricNameMaker::make(
            "mongodb.serverStatus.network.egressResponseRateLimiter.exemptedAdmissions");
    static constexpr MetricName kEgressResponseRateLimiterAddedToQueue = MetricNameMaker::make(
        "mongodb.serverStatus.network.egressResponseRateLimiter.addedToQueue");
    static constexpr MetricName kEgressResponseRateLimiterRemovedFromQueue = MetricNameMaker::make(
        "mongodb.serverStatus.network.egressResponseRateLimiter.removedFromQueue");
    static constexpr MetricName kEgressResponseRateLimiterInterruptedInQueue =
        MetricNameMaker::make(
            "mongodb.serverStatus.network.egressResponseRateLimiter.interruptedInQueue");
    static constexpr MetricName kEgressResponseRateLimiterTokensAcquired = MetricNameMaker::make(
        "mongodb.serverStatus.network.egressResponseRateLimiter.tokensAcquired");
    static constexpr MetricName kEgressResponseRateLimiterCurrentQueueDepth = MetricNameMaker::make(
        "mongodb.serverStatus.network.egressResponseRateLimiter.currentQueueDepth");
    static constexpr MetricName kEgressResponseRateLimiterTotalAvailableTokens =
        MetricNameMaker::make(
            "mongodb.serverStatus.network.egressResponseRateLimiter.totalAvailableTokens");
    static constexpr MetricName kEgressResponseRateLimiterAverageTimeQueuedMicros =
        MetricNameMaker::make(
            "mongodb.serverStatus.network.egressResponseRateLimiter.averageTimeQueuedMicros");
    static constexpr MetricName kEgressResponseRateLimiterTimeQueuedMicros = MetricNameMaker::make(
        "mongodb.serverStatus.network.egressResponseRateLimiter.timeQueuedMicros");

    // Query Execution Team Metrics
    static constexpr MetricName kQueryMemoryLoadSheddingOperationsShed =
        MetricNameMaker::make("mongodb.serverStatus.queryMemory.loadShedding.operationsShed");
    static constexpr MetricName kQueryMemoryLoadSheddingBytesShed =
        MetricNameMaker::make("mongodb.serverStatus.queryMemory.loadShedding.bytesShed");
    static constexpr MetricName kQueryMemoryLoadSheddingIdleCursorsShed =
        MetricNameMaker::make("mongodb.serverStatus.queryMemory.loadShedding.idleCursorsShed");
    static constexpr MetricName kQueryMemoryLoadSheddingIdleCursorBytesShed =
        MetricNameMaker::make("mongodb.serverStatus.queryMemory.loadShedding.idleCursorBytesShed");
    static constexpr MetricName kChangeStreamCursorsTotalOpened =
        MetricNameMaker::make("mongodb.serverStatus.metrics.changeStreams.cursor.totalOpened");
    static constexpr MetricName kChangeStreamCursorsLifespan =
        MetricNameMaker::make("mongodb.serverStatus.metrics.changeStreams.cursor.lifespan");
    static constexpr MetricName kChangeStreamCursorsOpenTotal =
        MetricNameMaker::make("mongodb.serverStatus.metrics.changeStreams.cursor.open.total");
    static constexpr MetricName kChangeStreamCursorsOpenPinned =
        MetricNameMaker::make("mongodb.serverStatus.metrics.changeStreams.cursor.open.pinned");
    static constexpr MetricName kChangeStreamCursorsOpenOptimeMin =
        MetricNameMaker::make("mongodb.serverStatus.metrics.changeStreams.cursor.open.optime.min");
    static constexpr MetricName kChangeStreamCursorsOpenOptimeMax =
        MetricNameMaker::make("mongodb.serverStatus.metrics.changeStreams.cursor.open.optime.max");
    static constexpr MetricName kChangeStreamBatchExecMicrosSum =
        MetricNameMaker::make("mongodb.serverStatus.metrics.changeStreams.batch.execMicros.sum");
    static constexpr MetricName kChangeStreamBatchShardLatencyMicrosSum = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.changeStreams.batch.shardLatencyMicros.sum");
    static constexpr MetricName kChangeStreamBatchConfigLatencyMicrosSum = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.changeStreams.batch.configLatencyMicros.sum");

    // BatchedEnrichmentStage's batch count. Counted before beginBatch(), so it can include
    // failed batch openings.
    static constexpr MetricName kChangeStreamUpdateLookupEnrichBatchesStarted =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.changeStreams.updateLookup.enrichBatchesStarted");
    static constexpr MetricName kSearchIdLookupEnrichBatchesStarted =
        MetricNameMaker::make("mongodb.serverStatus.metrics.search.idLookup.enrichBatchesStarted");

    // Number of documents that $_internalSearchIdLookup passed through a view after looking them
    // up. Does not include views that the local-read executor applies during the lookup.
    static constexpr MetricName kSearchIdLookupViewApplied =
        MetricNameMaker::make("mongodb.serverStatus.metrics.search.idLookup.view.applied");
    // Time, in microseconds, that $_internalSearchIdLookup spent passing one document through a
    // view after looking it up. Recorded once for each document counted in
    // kSearchIdLookupViewApplied.
    static constexpr MetricName kSearchIdLookupViewLatency =
        MetricNameMaker::make("mongodb.serverStatus.metrics.search.idLookup.view.latencyMicros");

    // Per-(consumer x engine) single-document lookup metrics for change stream updateLookup.
    static constexpr MetricName kChangeStreamUpdateLookupExpressFound = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.changeStreams.updateLookup.express.found");
    static constexpr MetricName kChangeStreamUpdateLookupExpressNotFound = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.changeStreams.updateLookup.express.notFound");
    static constexpr MetricName kChangeStreamUpdateLookupExpressNotHandled = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.changeStreams.updateLookup.express.notHandled");
    static constexpr MetricName kChangeStreamUpdateLookupExpressLatency = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.changeStreams.updateLookup.express.latencyMicros");
    static constexpr MetricName kChangeStreamUpdateLookupAggregationFound = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.changeStreams.updateLookup.aggregation.found");
    static constexpr MetricName kChangeStreamUpdateLookupAggregationNotFound =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.changeStreams.updateLookup.aggregation.notFound");
    static constexpr MetricName kChangeStreamUpdateLookupAggregationNotHandled =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.changeStreams.updateLookup.aggregation.notHandled");
    static constexpr MetricName kChangeStreamUpdateLookupAggregationLatency = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.changeStreams.updateLookup.aggregation.latencyMicros");
    static constexpr MetricName kChangeStreamUpdateLookupSbeFound =
        MetricNameMaker::make("mongodb.serverStatus.metrics.changeStreams.updateLookup.sbe.found");
    static constexpr MetricName kChangeStreamUpdateLookupSbeNotFound = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.changeStreams.updateLookup.sbe.notFound");
    static constexpr MetricName kChangeStreamUpdateLookupSbeNotHandled = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.changeStreams.updateLookup.sbe.notHandled");
    static constexpr MetricName kChangeStreamUpdateLookupSbeLatency = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.changeStreams.updateLookup.sbe.latencyMicros");
    // Per-(consumer x engine) single-document lookup metrics for search idLookup.
    static constexpr MetricName kSearchIdLookupSbeFound =
        MetricNameMaker::make("mongodb.serverStatus.metrics.search.idLookup.sbe.found");
    static constexpr MetricName kSearchIdLookupSbeNotFound =
        MetricNameMaker::make("mongodb.serverStatus.metrics.search.idLookup.sbe.notFound");
    static constexpr MetricName kSearchIdLookupSbeNotHandled =
        MetricNameMaker::make("mongodb.serverStatus.metrics.search.idLookup.sbe.notHandled");
    static constexpr MetricName kSearchIdLookupSbeLatency =
        MetricNameMaker::make("mongodb.serverStatus.metrics.search.idLookup.sbe.latencyMicros");
    static constexpr MetricName kSearchIdLookupAggregationFound =
        MetricNameMaker::make("mongodb.serverStatus.metrics.search.idLookup.aggregation.found");
    static constexpr MetricName kSearchIdLookupAggregationNotFound =
        MetricNameMaker::make("mongodb.serverStatus.metrics.search.idLookup.aggregation.notFound");
    static constexpr MetricName kSearchIdLookupAggregationNotHandled = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.search.idLookup.aggregation.notHandled");
    static constexpr MetricName kSearchIdLookupAggregationLatency = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.search.idLookup.aggregation.latencyMicros");

    static constexpr MetricName kChangeStreamErrorNonRetriableHistoryLost = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.changeStreams.error.nonRetriable.changeStreamHistoryLost");
    static constexpr MetricName kChangeStreamErrorNonRetriableFatalError = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.changeStreams.error.nonRetriable.changeStreamFatalError");
    static constexpr MetricName kChangeStreamErrorNonRetriableEndOfTransactionEvicted =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.changeStreams.error.nonRetriable."
            "endOfTransactionEvicted");
    static constexpr MetricName kChangeStreamErrorNonRetriableBsonObjectTooLarge =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.changeStreams.error.nonRetriable.bsonObjectTooLarge");
    static constexpr MetricName kChangeStreamErrorNonRetriableOther = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.changeStreams.error.nonRetriable.other");
    static constexpr MetricName kChangeStreamErrorRetriableInterruptedDueToReplStateChange =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.changeStreams.error.retriable."
            "interruptedDueToReplStateChange");
    static constexpr MetricName kChangeStreamErrorRetriableRetryChangeStream =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.changeStreams.error.retriable.retryChangeStream");
    static constexpr MetricName kChangeStreamErrorRetriableOther =
        MetricNameMaker::make("mongodb.serverStatus.metrics.changeStreams.error.retriable.other");
    static constexpr MetricName kChangeStreamErrorConvertedUserPipeline = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.changeStreams.error.converted.userPipeline");
    static constexpr MetricName kChangeStreamErrorConvertedInternalPipeline = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.changeStreams.error.converted.internalPipeline");
    static constexpr MetricName kChangeStreamErrorConvertedHistoryLost = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.changeStreams.error.converted.changeStreamHistoryLost");
    static constexpr MetricName kChangeStreamErrorConvertedResumedTokenFilteredOut =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.changeStreams.error.converted."
            "changeStreamResumedTokenFilteredOut");
    static constexpr MetricName kChangeStreamErrorConvertedBsonObjectTooLarge =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.changeStreams.error.converted.bsonObjectTooLarge");
    static constexpr MetricName kChangeStreamOptionShowExpandedEvents = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.changeStreams.option.showExpandedEvents");
    static constexpr MetricName kChangeStreamOptionShowMigrationEvents = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.changeStreams.option.showMigrationEvents");
    static constexpr MetricName kChangeStreamOptionShowSystemEvents =
        MetricNameMaker::make("mongodb.serverStatus.metrics.changeStreams.option.showSystemEvents");
    static constexpr MetricName kChangeStreamOptionShowRawUpdateDescription = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.changeStreams.option.showRawUpdateDescription");
    static constexpr MetricName kChangeStreamOptionIgnoreRemovedShards = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.changeStreams.option.ignoreRemovedShards");
    static constexpr MetricName kChangeStreamOptionShowEndOfTransactionWhenAvailable =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.changeStreams.option.showEndOfTransaction.whenAvailable");
    static constexpr MetricName kChangeStreamOptionShowEndOfTransactionRequired =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.changeStreams.option.showEndOfTransaction.required");
    static constexpr MetricName kChangeStreamOptionMatchCollectionUUIDForUpdateLookup =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.changeStreams.option.matchCollectionUUIDForUpdateLookup");
    static constexpr MetricName kChangeStreamOptionStartAfter =
        MetricNameMaker::make("mongodb.serverStatus.metrics.changeStreams.option.startAfter");
    static constexpr MetricName kChangeStreamOptionResumeAfter =
        MetricNameMaker::make("mongodb.serverStatus.metrics.changeStreams.option.resumeAfter");
    static constexpr MetricName kChangeStreamOptionStartAtOperationTime = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.changeStreams.option.startAtOperationTime");
    static constexpr MetricName kChangeStreamOptionFullDocumentRequired = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.changeStreams.option.fullDocument.required");
    static constexpr MetricName kChangeStreamOptionFullDocumentUpdateLookup = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.changeStreams.option.fullDocument.updateLookup");
    static constexpr MetricName kChangeStreamOptionFullDocumentWhenAvailable =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.changeStreams.option.fullDocument.whenAvailable");
    static constexpr MetricName kChangeStreamOptionFullDocumentBeforeChangeRequired =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.changeStreams.option.fullDocumentBeforeChange.required");
    static constexpr MetricName kChangeStreamOptionFullDocumentBeforeChangeWhenAvailable =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.changeStreams.option.fullDocumentBeforeChange."
            "whenAvailable");
    static constexpr MetricName kChangeStreamScopeCluster =
        MetricNameMaker::make("mongodb.serverStatus.metrics.changeStreams.scope.cluster");
    static constexpr MetricName kChangeStreamScopeDb =
        MetricNameMaker::make("mongodb.serverStatus.metrics.changeStreams.scope.db");
    static constexpr MetricName kChangeStreamScopeCollection =
        MetricNameMaker::make("mongodb.serverStatus.metrics.changeStreams.scope.collection");
    static constexpr MetricName kChangeStreamOptionCursorBatchSize =
        MetricNameMaker::make("mongodb.serverStatus.metrics.changeStreams.option.cursor.batchSize");
    static constexpr MetricName kChangeStreamOptionCursorMaxAwaitTimeMS = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.changeStreams.option.cursor.maxAwaitTimeMS");
    static constexpr MetricName kChangeStreamCursorDocsReturned =
        MetricNameMaker::make("mongodb.serverStatus.metrics.changeStreams.cursor.docsReturned");
    static constexpr MetricName kChangeStreamCursorBytesReturned =
        MetricNameMaker::make("mongodb.serverStatus.metrics.changeStreams.cursor.bytesReturned");
    static constexpr MetricName kChangeStreamCursorBatchesReturned =
        MetricNameMaker::make("mongodb.serverStatus.metrics.changeStreams.cursor.batchesReturned");
    static constexpr MetricName kChangeStreamCursorDocsExamined =
        MetricNameMaker::make("mongodb.serverStatus.metrics.changeStreams.cursor.docsExamined");
    static constexpr MetricName kChangeStreamCursorBytesRead =
        MetricNameMaker::make("mongodb.serverStatus.metrics.changeStreams.cursor.bytesRead");

    // Per-state entry counters for the v2 change stream topology-handler stage's state machine.
    // 'kUninitialized' has no counter: it is the initial state and transitions back to it are
    // forbidden, so an entry counter would read zero forever.
    static constexpr MetricName kChangeStreamShardTargetingTopologyStateWaiting =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.changeStreams.shardTargeting.topologyState.waiting");
    static constexpr MetricName kChangeStreamShardTargetingTopologyStateFetchingInitialization =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.changeStreams.shardTargeting.topologyState."
            "fetchingInitialization");
    static constexpr MetricName kChangeStreamShardTargetingTopologyStateFetchingGettingChangeEvent =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.changeStreams.shardTargeting.topologyState."
            "fetchingGettingChangeEvent");
    static constexpr MetricName
        kChangeStreamShardTargetingTopologyStateFetchingStartingChangeStreamSegment =
            MetricNameMaker::make(
                "mongodb.serverStatus.metrics.changeStreams.shardTargeting.topologyState."
                "fetchingStartingChangeStreamSegment");
    static constexpr MetricName
        kChangeStreamShardTargetingTopologyStateFetchingNormalGettingChangeEvent =
            MetricNameMaker::make(
                "mongodb.serverStatus.metrics.changeStreams.shardTargeting.topologyState."
                "fetchingNormalGettingChangeEvent");
    static constexpr MetricName
        kChangeStreamShardTargetingTopologyStateFetchingDegradedGettingChangeEvent =
            MetricNameMaker::make(
                "mongodb.serverStatus.metrics.changeStreams.shardTargeting.topologyState."
                "fetchingDegradedGettingChangeEvent");
    static constexpr MetricName kChangeStreamShardTargetingTopologyStateDowngrading =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.changeStreams.shardTargeting.topologyState.downgrading");
    static constexpr MetricName kChangeStreamShardTargetingTopologyStateFinal =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.changeStreams.shardTargeting.topologyState.final");

    // Gauge for the number of v2 change streams currently in degraded mode.
    static constexpr MetricName kChangeStreamShardTargetingDegraded =
        MetricNameMaker::make("mongodb.serverStatus.metrics.changeStreams.shardTargeting.degraded");

    // Per-(scope, db-presence) counters for the v2 change stream shard targeters' event-handler
    // installations. The collection- and database-scoped targeters install a db-present or
    // db-absent handler whenever they (re-)initialize; the all-databases targeter does not use
    // the db-present/db-absent split and gets a single install counter.
    static constexpr MetricName kChangeStreamShardTargetingTargeterScopeCollectionDbPresent =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.changeStreams.shardTargeting.targeterScope.collection."
            "dbPresent");
    static constexpr MetricName kChangeStreamShardTargetingTargeterScopeCollectionDbAbsent =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.changeStreams.shardTargeting.targeterScope.collection."
            "dbAbsent");
    static constexpr MetricName kChangeStreamShardTargetingTargeterScopeDatabaseDbPresent =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.changeStreams.shardTargeting.targeterScope.database."
            "dbPresent");
    static constexpr MetricName kChangeStreamShardTargetingTargeterScopeDatabaseDbAbsent =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.changeStreams.shardTargeting.targeterScope.database."
            "dbAbsent");
    static constexpr MetricName kChangeStreamShardTargetingTargeterScopeAllDatabases =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.changeStreams.shardTargeting.targeterScope.allDatabases");

    // Counters for the control events observed by the v2 change stream shard targeter.
    static constexpr MetricName kChangeStreamShardTargetingControlEventMoveChunk =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.changeStreams.shardTargeting.controlEvents.moveChunk");
    static constexpr MetricName kChangeStreamShardTargetingControlEventMovePrimary =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.changeStreams.shardTargeting.controlEvents.movePrimary");
    static constexpr MetricName kChangeStreamShardTargetingControlEventNamespacePlacementChanged =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.changeStreams.shardTargeting.controlEvents."
            "namespacePlacementChanged");
    static constexpr MetricName kChangeStreamShardTargetingControlEventDatabaseCreated =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.changeStreams.shardTargeting.controlEvents."
            "databaseCreated");

    // Outcome counters and latency histogram for the placement-history lookups issued by the v2
    // change stream shard targeter (all callers of HistoricalPlacementFetcherImpl::fetch()).
    static constexpr MetricName kChangeStreamShardTargetingPlacementHistoryLookupOk =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.changeStreams.shardTargeting.placementHistoryLookup.ok");
    static constexpr MetricName kChangeStreamShardTargetingPlacementHistoryLookupFutureClusterTime =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.changeStreams.shardTargeting.placementHistoryLookup."
            "futureClusterTime");
    static constexpr MetricName kChangeStreamShardTargetingPlacementHistoryLookupNotAvailable =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.changeStreams.shardTargeting.placementHistoryLookup."
            "notAvailable");
    static constexpr MetricName kChangeStreamShardTargetingPlacementHistoryLookupLatencyMillis =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.changeStreams.shardTargeting.placementHistoryLookup."
            "latencyMillis");

    static constexpr MetricName kChangeStreamEndOfTransactionRebuildsSucceeded =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.changeStreams.endOfTransaction.rebuilds.succeeded");
    static constexpr MetricName kChangeStreamEndOfTransactionRebuildsFailed = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.changeStreams.endOfTransaction.rebuilds.failed");
    static constexpr MetricName kChangeStreamEndOfTransactionRebuildTimeMicros =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.changeStreams.endOfTransaction.rebuildTimeMicros");
    static constexpr MetricName kChangeStreamEndOfTransactionSynthesisTransactionsEvictedEntries =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.changeStreams.endOfTransaction.synthesis.transactions."
            "evictedEntries");
    static constexpr MetricName kChangeStreamEndOfTransactionSynthesisPbrtBumps =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.changeStreams.endOfTransaction.synthesis.pbrtBumps");
    static constexpr MetricName kChangeStreamEndOfTransactionSynthesisTransactionsTracked =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.changeStreams.endOfTransaction."
            "synthesis.transactions.tracked");
    static constexpr MetricName kChangeStreamEndOfTransactionSynthesisTransactionsTrackedBytes =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.changeStreams.endOfTransaction."
            "synthesis.transactions.trackedBytes");
    static constexpr MetricName kChangeStreamEndOfTransactionCompletedWithRemovedShards =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.changeStreams.endOfTransaction."
            "completedWithRemovedShards");
    static constexpr MetricName kChangeStreamEndOfTransactionLookbackDistanceExceeded =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.changeStreams.endOfTransaction.lookbackDistanceExceeded");
    static constexpr MetricName kChangeStreamEndOfTransactionRequiredMissingMetadata =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.changeStreams.endOfTransaction.requiredMissingMetadata");
    static constexpr MetricName kChangeStreamEventEndOfTransactionTransformed =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.changeStreams.event.endOfTransaction.transformed");
    static constexpr MetricName kChangeStreamEventEndOfTransactionEmitted = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.changeStreams.event.endOfTransaction.emitted");
    static constexpr MetricName kChangeStreamEventEndOfTransactionControl = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.changeStreams.event.endOfTransaction.control");
    static constexpr MetricName kChangeStreamEndOfTransactionAllowEndOfTransaction =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.changeStreams.endOfTransaction.allowEndOfTransaction");

    // Storage Execution Team Metrics
    static constexpr MetricName kIndexBuildsActive =
        MetricNameMaker::make("mongodb.serverStatus.indexBuilds.active");
    static constexpr MetricName kIndexBuildsStarted =
        MetricNameMaker::make("mongodb.serverStatus.indexBuilds.started");
    static constexpr MetricName kIndexBuildsSucceeded =
        MetricNameMaker::make("mongodb.serverStatus.indexBuilds.succeeded");
    static constexpr MetricName kIndexBuildsFailed =
        MetricNameMaker::make("mongodb.serverStatus.indexBuilds.failed");
    static constexpr MetricName kIndexBuildsToBeResumed =
        MetricNameMaker::make("mongodb.serverStatus.indexBuilds.to_be_resumed");
    static constexpr MetricName kIndexBuildSideWritesInserted =
        MetricNameMaker::make("mongodb.serverStatus.indexBuilds.sideWrites.inserted");
    static constexpr MetricName kIndexBuildSideWritesDeleted =
        MetricNameMaker::make("mongodb.serverStatus.indexBuilds.sideWrites.deleted");
    static constexpr MetricName kIndexBuildSideWritesMultikey =
        MetricNameMaker::make("mongodb.serverStatus.indexBuilds.sideWrites.multikey");
    static constexpr MetricName kIndexBuildSideWritesDrained =
        MetricNameMaker::make("mongodb.serverStatus.indexBuilds.sideWrites.drained");
    static constexpr MetricName kIndexBuildSideWritesDrainDuration =
        MetricNameMaker::make("mongodb.serverStatus.indexBuilds.sideWrites.drainDuration");
    static constexpr MetricName kIndexBuildSideWritesDrainBytes =
        MetricNameMaker::make("mongodb.serverStatus.indexBuilds.sideWrites.drainBytes");
    static constexpr MetricName kIndexBuildSideWritesDrainYields =
        MetricNameMaker::make("mongodb.serverStatus.indexBuilds.sideWrites.drainYields");
    static constexpr MetricName kReplicatedFastCountFlushSuccessCount = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.replicatedFastCount.flush.successCount");
    static constexpr MetricName kReplicatedFastCountFlushFailureCount = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.replicatedFastCount.flush.failureCount");
    static constexpr MetricName kReplicatedFastCountFlushTimeMsMin =
        MetricNameMaker::make("mongodb.serverStatus.metrics.replicatedFastCount.flushTime.min");
    static constexpr MetricName kReplicatedFastCountFlushTimeMsMax =
        MetricNameMaker::make("mongodb.serverStatus.metrics.replicatedFastCount.flushTime.max");
    static constexpr MetricName kReplicatedFastCountFlushTimeMsTotal =
        MetricNameMaker::make("mongodb.serverStatus.metrics.replicatedFastCount.flushTime.total");
    static constexpr MetricName kReplicatedFastCountFlushedDocsMin =
        MetricNameMaker::make("mongodb.serverStatus.metrics.replicatedFastCount.flushed_docs.min");
    static constexpr MetricName kReplicatedFastCountFlushedDocsMax =
        MetricNameMaker::make("mongodb.serverStatus.metrics.replicatedFastCount.flushed_docs.max");
    static constexpr MetricName kReplicatedFastCountFlushedDocsTotal = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.replicatedFastCount.flushed_docs.total");
    static constexpr MetricName kReplicatedFastCountInsertCount =
        MetricNameMaker::make("mongodb.serverStatus.metrics.replicatedFastCount.insertCount");
    static constexpr MetricName kReplicatedFastCountUpdateCount =
        MetricNameMaker::make("mongodb.serverStatus.metrics.replicatedFastCount.updateCount");
    static constexpr MetricName kReplicatedFastCountCheckpointOplogEntriesProcessed =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.replicatedFastCount.checkpoint.oplogEntriesProcessed");
    static constexpr MetricName kReplicatedFastCountCheckpointOplogEntriesSkipped =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.replicatedFastCount.checkpoint.oplogEntriesSkipped");
    static constexpr MetricName kReplicatedFastCountCheckpointSizeCountEntriesProcessed =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.replicatedFastCount.checkpoint."
            "sizeCountEntriesProcessed");
    static constexpr MetricName kReplicatedFastCountValidationSuccessCount = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.replicatedFastCount.validation.successCount");
    static constexpr MetricName kReplicatedFastCountValidationFailureCount = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.replicatedFastCount.validation.failureCount");
    static constexpr MetricName kReplicatedFastCountValidationEntriesValidated =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.replicatedFastCount.validation.entriesValidated");
    static constexpr MetricName kReplicatedFastCountValidationHashesValidated =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.replicatedFastCount.validation.hashesValidated");
    static constexpr MetricName kReplicatedFastCountValidationPendingIntervals =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.replicatedFastCount.validation.pendingIntervals");
    static constexpr MetricName kReplicatedFastCountValidationIntervalLagSecs =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.replicatedFastCount.validation.intervalLagSecs");
    static constexpr MetricName kReplicatedFastCountOplogLagSecs =
        MetricNameMaker::make("mongodb.serverStatus.metrics.replicatedFastCount.oplogLagSecs");
    static constexpr MetricName kReplicatedFastCountTailerIsRunning =
        MetricNameMaker::make("mongodb.serverStatus.metrics.replicatedFastCount.tailer.isRunning");
    static constexpr MetricName kReplicatedFastCountFlusherIsRunning =
        MetricNameMaker::make("mongodb.serverStatus.metrics.replicatedFastCount.flusher.isRunning");
    static constexpr MetricName kReplicatedFastCountTailerFailureCount = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.replicatedFastCount.tailer.failureCount");
    static constexpr MetricName kReplicatedFastCountFlushRetriedCount = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.replicatedFastCount.flush.retriedCount");
    static constexpr MetricName kReplicatedFastCountTailerRetriedScanCount = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.replicatedFastCount.tailer.retriedScanCount");
    static constexpr MetricName kReplicatedFastCountWatermarksWritten =
        MetricNameMaker::make("mongodb.serverStatus.metrics.replicatedFastCount.watermarksWritten");
    static constexpr MetricName kReplicatedFastCountTailerWatermarksSeen = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.replicatedFastCount.tailer.watermarksSeen");
    static constexpr MetricName kReplicatedFastCountWatermarksRecorded = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.replicatedFastCount.validation.watermarksRecorded");
    static constexpr MetricName kReplicatedFastCountWatermarksEvicted = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.replicatedFastCount.validation.watermarksEvicted");
    static constexpr MetricName kReplicatedFastCountCheckpointsSkipped = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.replicatedFastCount.validation.checkpointsSkipped");
    static constexpr MetricName kReplicatedFastCountWatermarkAwaitTimeMsTotal =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.replicatedFastCount.flush.watermarkAwaitTime.total");
    static constexpr MetricName kReplicatedFastCountValidatorCallCount = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.replicatedFastCount.validation.callCount");
    static constexpr MetricName kReplicatedFastCountValidatorTimeMsTotal = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.replicatedFastCount.validation.validationTime.total");

    static constexpr MetricName kInternodeConsistencyHashMismatchInsert = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.repl.internodeConsistency.hashMismatch.insert");
    static constexpr MetricName kInternodeConsistencyHashMismatchUpdate = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.repl.internodeConsistency.hashMismatch.update");
    static constexpr MetricName kInternodeConsistencyHashMismatchDelete = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.repl.internodeConsistency.hashMismatch.delete");

    static constexpr MetricName kReplMemberOpTimeWentBackInTime =
        MetricNameMaker::make("mongodb.serverStatus.metrics.repl.memberOpTimeWentBackInTime");
    static constexpr MetricName kReplApproxSecondsMemberOpTimeBehindMax = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.repl.approxSecondsMemberOpTimeBehindMax");
    static constexpr MetricName kReplMemberOpTimeCaughtUpToMax =
        MetricNameMaker::make("mongodb.serverStatus.metrics.repl.memberOpTimeCaughtUpToMax");

    static constexpr MetricName kIndexBuildCompletedDurationMillis =
        MetricNameMaker::make("mongodb.index_builds.completed.duration_millis");
    static constexpr MetricName kIndexBuildCompletedKeysWritten =
        MetricNameMaker::make("mongodb.index_builds.completed.keys_written");
    static constexpr MetricName kIndexBuildCompletedBytesWritten =
        MetricNameMaker::make("mongodb.index_builds.completed.data_written");
    static constexpr MetricName kIndexBuildKeysProcessed =
        MetricNameMaker::make("mongodb.serverStatus.metrics.indexBuilds.keysProcessed");
    static constexpr MetricName kIndexBuildBytesProcessed =
        MetricNameMaker::make("mongodb.serverStatus.metrics.indexBuilds.bytesProcessed");
    static constexpr MetricName kIndexBuildPhasesDuration =
        MetricNameMaker::make("mongodb.serverStatus.metrics.indexBuilds.phaseDurationMicros");
    static constexpr MetricName kIndexBuildDocsScanned =
        MetricNameMaker::make("mongodb.serverStatus.indexBuilds.docsScanned");
    static constexpr MetricName kIndexBuildBytesScanned =
        MetricNameMaker::make("mongodb.serverStatus.indexBuilds.bytesScanned");
    static constexpr MetricName kIndexBuildResumeStarted =
        MetricNameMaker::make("mongodb.serverStatus.indexBuilds.resume.started");
    static constexpr MetricName kIndexBuildResumeSucceeded =
        MetricNameMaker::make("mongodb.serverStatus.indexBuilds.resume.succeeded");
    static constexpr MetricName kIndexBuildResumeFailed =
        MetricNameMaker::make("mongodb.serverStatus.indexBuilds.resume.failed");

    static constexpr MetricName kTtlPasses =
        MetricNameMaker::make("mongodb.serverStatus.metrics.ttl.passes");
    static constexpr MetricName kTtlSubPasses =
        MetricNameMaker::make("mongodb.serverStatus.metrics.ttl.subPasses");
    static constexpr MetricName kTtlDuration =
        MetricNameMaker::make("mongodb.serverStatus.metrics.ttl.durationMicros");
    static constexpr MetricName kTtlDeletedDocuments =
        MetricNameMaker::make("mongodb.serverStatus.metrics.ttl.deletedDocuments");
    static constexpr MetricName kTtlDeletedKeys =
        MetricNameMaker::make("mongodb.serverStatus.metrics.ttl.deletedKeys");
    static constexpr MetricName kTtlExaminedDocuments =
        MetricNameMaker::make("mongodb.serverStatus.metrics.ttl.examinedDocuments");
    static constexpr MetricName kTtlExaminedKeys =
        MetricNameMaker::make("mongodb.serverStatus.metrics.ttl.examinedKeys");
    static constexpr MetricName kTtlInvalidTtlIndexSkips =
        MetricNameMaker::make("mongodb.serverStatus.metrics.ttl.invalidTTLIndexSkips");
    static constexpr MetricName kTtlTimeQueuedForTickets =
        MetricNameMaker::make("mongodb.serverStatus.metrics.ttl.timeQueuedForTicketsMicros");
    static constexpr MetricName kTtlTimeProcessingWithTickets =
        MetricNameMaker::make("mongodb.serverStatus.metrics.ttl.timeProcessingWithTicketsMicros");
    static constexpr MetricName kTtlTicketAdmissions =
        MetricNameMaker::make("mongodb.serverStatus.metrics.ttl.ticketAdmissions");
    static constexpr MetricName kTtlLowPriorityTicketAdmissions =
        MetricNameMaker::make("mongodb.serverStatus.metrics.ttl.lowPriorityTicketAdmissions");
    static constexpr MetricName kTtlQueuedForTickets =
        MetricNameMaker::make("mongodb.serverStatus.metrics.ttl.queuedForTickets");
    static constexpr MetricName kIndexCount =
        MetricNameMaker::make("mongodb.serverStatus.indexStats.count");
    static constexpr MetricName kIndexStatsMultikeyNewPathsOrdinaryInTransaction =
        MetricNameMaker::make(
            "mongodb.serverStatus.indexStats.multikey.newPaths.ordinary.inTransaction");
    static constexpr MetricName kIndexStatsMultikeyNewPathsOrdinaryOutsideTransaction =
        MetricNameMaker::make(
            "mongodb.serverStatus.indexStats.multikey.newPaths.ordinary.outsideTransaction");
    static constexpr MetricName kIndexStatsMultikeyNewPathsWildcardInTransaction =
        MetricNameMaker::make(
            "mongodb.serverStatus.indexStats.multikey.newPaths.wildcard.inTransaction");
    static constexpr MetricName kIndexStatsMultikeyNewPathsWildcardOutsideTransaction =
        MetricNameMaker::make(
            "mongodb.serverStatus.indexStats.multikey.newPaths.wildcard.outsideTransaction");
    static constexpr MetricName kIndexStatsMultikeySideTransactions =
        MetricNameMaker::make("mongodb.serverStatus.indexStats.multikey.sideTransactions");

    static constexpr MetricName kIndexBuildsTotal =
        MetricNameMaker::make("mongodb.serverStatus.indexBuilds.total");
    static constexpr MetricName kIndexBuildPhasesCommit =
        MetricNameMaker::make("mongodb.serverStatus.indexBuilds.phases.commit");
    static constexpr MetricName kIndexBuildsLastCommittedMillis = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.indexBuilds.phases.lastCommittedMillis");

    static constexpr MetricName kIndexBulkBuilderNumSorted =
        MetricNameMaker::make("mongodb.serverStatus.indexBulkBuilder.numSorted");
    static constexpr MetricName kIndexBulkBuilderBytesSorted =
        MetricNameMaker::make("mongodb.serverStatus.indexBulkBuilder.bytesSorted");
    static constexpr MetricName kIndexBulkBuilderBytesSpilled =
        MetricNameMaker::make("mongodb.serverStatus.indexBulkBuilder.bytesSpilled");
    static constexpr MetricName kIndexBulkBuilderBytesSpilledUncompressed =
        MetricNameMaker::make("mongodb.serverStatus.indexBulkBuilder.bytesSpilledUncompressed");
    static constexpr MetricName kIndexBulkBuilderMemUsage =
        MetricNameMaker::make("mongodb.serverStatus.indexBulkBuilder.memUsage");
    static constexpr MetricName kIndexBulkBuilderSpilledRanges =
        MetricNameMaker::make("mongodb.serverStatus.indexBulkBuilder.spilledRanges");
    static constexpr MetricName kBatchedWriteApplyOpsChainsTotal =
        MetricNameMaker::make("mongodb.serverStatus.metrics.batchedWrites.applyOpsChains.total");
    static constexpr MetricName kBatchedWriteApplyOpsChainsWithContainerOps = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.batchedWrites.applyOpsChains.withContainerOps");

    // Replication Team Metrics
    static constexpr MetricName kOplogApplyBytes =
        MetricNameMaker::make("mongodb.oplog.apply.bytes");
    static constexpr MetricName kOplogApplyBufferCount =
        MetricNameMaker::make("mongodb.serverStatus.metrics.repl.buffer.apply.count");
    static constexpr MetricName kOplogApplyBufferSize =
        MetricNameMaker::make("mongodb.serverStatus.metrics.repl.buffer.apply.sizeBytes");
    static constexpr MetricName kOplogApplyBufferMaxSize =
        MetricNameMaker::make("mongodb.serverStatus.metrics.repl.buffer.apply.maxSizeBytes");
    static constexpr MetricName kOplogApplyBufferMaxCount =
        MetricNameMaker::make("mongodb.serverStatus.metrics.repl.buffer.apply.maxCount");
    static constexpr MetricName kOplogWriteBufferCount =
        MetricNameMaker::make("mongodb.serverStatus.metrics.repl.buffer.write.count");
    static constexpr MetricName kOplogWriteBufferSize =
        MetricNameMaker::make("mongodb.serverStatus.metrics.repl.buffer.write.sizeBytes");
    static constexpr MetricName kOplogWriteBufferMaxSize =
        MetricNameMaker::make("mongodb.serverStatus.metrics.repl.buffer.write.maxSizeBytes");
    static constexpr MetricName kApplyBatchesNum =
        MetricNameMaker::make("mongodb.serverStatus.metrics.repl.apply.batches.num");
    static constexpr MetricName kApplyBatchesTotalMillis =
        MetricNameMaker::make("mongodb.serverStatus.metrics.repl.apply.batches.totalMillis");
    static constexpr MetricName kInitialSyncFailedAttempts =
        MetricNameMaker::make("mongodb.serverStatus.metrics.repl.initialSync.failedAttempts");
    static constexpr MetricName kInitialSyncFailures =
        MetricNameMaker::make("mongodb.serverStatus.metrics.repl.initialSync.failures");
    static constexpr MetricName kInitialSyncCompleted =
        MetricNameMaker::make("mongodb.serverStatus.metrics.repl.initialSync.completed");
    static constexpr MetricName kInitialSyncInitiatingSetRewindRewound = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.repl.initialSync.initiatingSetRewind.rewound");
    static constexpr MetricName kInitialSyncInitiatingSetRewindSkippedTooOld =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.repl.initialSync.initiatingSetRewind.skippedTooOld");
    static constexpr MetricName kInitialSyncInitiatingSetRewindOldestEntryParseFailures =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.repl.initialSync.initiatingSetRewind."
            "oldestEntryParseFailures");
    static constexpr MetricName kInitialSyncInitiatingSetRewindDisabledAfterFailedAttempt =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.repl.initialSync.initiatingSetRewind."
            "disabledAfterFailedAttempt");
    static constexpr MetricName kReplNetworkBytes =
        MetricNameMaker::make("mongodb.serverStatus.metrics.repl.network.bytes");
    static constexpr MetricName kReplNetworkBytesSent =
        MetricNameMaker::make("mongodb.serverStatus.metrics.repl.network.bytesSent");
    static constexpr MetricName kReplNetworkOplogConnectionResets =
        MetricNameMaker::make("mongodb.serverStatus.metrics.repl.network.oplogConnectionResets");
    static constexpr MetricName kReplNetworkOplogConnectionDisconnectedMillis =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.repl.network.oplogConnectionDisconnectedMillis");
    static constexpr MetricName kGetLastErrorWtimeNum =
        MetricNameMaker::make("mongodb.serverStatus.metrics.getLastError.wtime.num");
    static constexpr MetricName kGetLastErrorWtimeTotalMillis =
        MetricNameMaker::make("mongodb.serverStatus.metrics.getLastError.wtime.totalMillis");
    static constexpr MetricName kGetLastErrorWtimeouts =
        MetricNameMaker::make("mongodb.serverStatus.metrics.getLastError.wtimeouts");
    static constexpr MetricName kGetLastErrorDefaultWtimeouts =
        MetricNameMaker::make("mongodb.serverStatus.metrics.getLastError.default.wtimeouts");
    static constexpr MetricName kGetLastErrorDefaultUnsatisfiable =
        MetricNameMaker::make("mongodb.serverStatus.metrics.getLastError.default.unsatisfiable");
    static constexpr MetricName kPipelinedApplyOpsDispatched =
        MetricNameMaker::make("mongodb.serverStatus.metrics.repl.pipelinedApply.opsDispatched");
    static constexpr MetricName kPipelinedApplyOpsAppliedByWorkers = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.repl.pipelinedApply.opsAppliedByWorkers");
    static constexpr MetricName kPipelinedApplyOpsDrained =
        MetricNameMaker::make("mongodb.serverStatus.metrics.repl.pipelinedApply.opsDrained");
    static constexpr MetricName kPipelinedApplyOpsQueued =
        MetricNameMaker::make("mongodb.serverStatus.metrics.repl.pipelinedApply.opsQueued");
    static constexpr MetricName kPipelinedApplyQueueDepthMin =
        MetricNameMaker::make("mongodb.serverStatus.metrics.repl.pipelinedApply.queueDepthMin");
    static constexpr MetricName kPipelinedApplyQueueDepthMax =
        MetricNameMaker::make("mongodb.serverStatus.metrics.repl.pipelinedApply.queueDepthMax");
    static constexpr MetricName kPipelinedApplyLastAppliedAdvancements = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.repl.pipelinedApply.lastAppliedAdvancements");
    static constexpr MetricName kPipelinedApplyBatcherWaitMicros =
        MetricNameMaker::make("mongodb.serverStatus.metrics.repl.pipelinedApply.batcherWaitMicros");
    static constexpr MetricName kPipelinedApplyDispatchMicros =
        MetricNameMaker::make("mongodb.serverStatus.metrics.repl.pipelinedApply.dispatchMicros");
    static constexpr MetricName kPipelinedApplyBackpressureMicros = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.repl.pipelinedApply.backpressureMicros");
    static constexpr MetricName kPipelinedApplyDrainMicros =
        MetricNameMaker::make("mongodb.serverStatus.metrics.repl.pipelinedApply.drainMicros");
    static constexpr MetricName kPipelinedApplySerializedApplyMicros = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.repl.pipelinedApply.serializedApplyMicros");
    static constexpr MetricName kPipelinedApplyPublishWaitMicros =
        MetricNameMaker::make("mongodb.serverStatus.metrics.repl.pipelinedApply.publishWaitMicros");
    static constexpr MetricName kPipelinedApplyWorkerApplyMicros =
        MetricNameMaker::make("mongodb.serverStatus.metrics.repl.pipelinedApply.workerApplyMicros");
    static constexpr MetricName kPipelinedApplyAdvancerPublishMicros = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.repl.pipelinedApply.advancerPublishMicros");
    static constexpr MetricName kPipelinedApplyAdvancerMultikeyMicros = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.repl.pipelinedApply.advancerMultikeyMicros");
    static constexpr MetricName kPipelinedApplyBatchPublishMicros = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.repl.pipelinedApply.batchPublishMicros");
    static constexpr MetricName kPipelinedApplyOpsReceived =
        MetricNameMaker::make("mongodb.serverStatus.metrics.repl.pipelinedApply.opsReceived");
    static constexpr MetricName kPipelinedApplyReceivedBytesApplied = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.repl.pipelinedApply.receivedBytesApplied");


    // DB Integration & Observability Team Metrics

    // System Health
    static constexpr MetricName kCpuTime = MetricNameMaker::make("mongodb.system.cpu.time");
    static constexpr MetricName kCpuUtilization =
        MetricNameMaker::make("mongodb.system.cpu.utilization");
    static constexpr MetricName kThreadActive =
        MetricNameMaker::make("mongodb.system.thread.active");
    static constexpr MetricName kThreadQueued =
        MetricNameMaker::make("mongodb.system.thread.queued");
    static constexpr MetricName kFdOpen = MetricNameMaker::make("mongodb.system.fd.open");
    static constexpr MetricName kSystemHealthCollectErrors =
        MetricNameMaker::make("mongodb.systemHealth.collectErrors");

    // Host-wide TCP loss counters
    static constexpr MetricName kTcpRetransmittedSegments =
        MetricNameMaker::make("mongodb.system.network.tcp.retransmitted_segments");
    static constexpr MetricName kTcpFastRetransmits =
        MetricNameMaker::make("mongodb.system.network.tcp.fast_retransmits");
    static constexpr MetricName kTcpRetransmitTimeouts =
        MetricNameMaker::make("mongodb.system.network.tcp.retransmit_timeouts");
    static constexpr MetricName kTcpLostRetransmits =
        MetricNameMaker::make("mongodb.system.network.tcp.lost_retransmits");
    static constexpr MetricName kTcpSackRecoveries =
        MetricNameMaker::make("mongodb.system.network.tcp.sack_recoveries");
    static constexpr MetricName kTcpDelayedAckLost =
        MetricNameMaker::make("mongodb.system.network.tcp.delayed_ack_lost");
    static constexpr MetricName kTcpListenOverflows =
        MetricNameMaker::make("mongodb.system.network.tcp.listen_overflows");

    static constexpr MetricName kProcessCpuTime = MetricNameMaker::make("mongodb.process.cpu.time");
    static constexpr MetricName kProcessCpuUtilization =
        MetricNameMaker::make("mongodb.process.cpu.utilization");
    static constexpr MetricName kProcessContextSwitches =
        MetricNameMaker::make("mongodb.process.context.switch");
    static constexpr MetricName kProcessThreadCount =
        MetricNameMaker::make("mongodb.process.threads.count");
    static constexpr MetricName kProcessPagingFaults =
        MetricNameMaker::make("mongodb.process.paging.faults");
    static constexpr MetricName kProcessHealthCollectErrors =
        MetricNameMaker::make("mongodb.process.collectErrors");

    // Global Lock
    static constexpr MetricName kGlobalLockTotalTime =
        MetricNameMaker::make("mongodb.serverStatus.globalLock.totalTime");
    static constexpr MetricName kGlobalLockCurrentQueueTotal =
        MetricNameMaker::make("mongodb.serverStatus.globalLock.currentQueue.total");
    static constexpr MetricName kGlobalLockCurrentQueueReaders =
        MetricNameMaker::make("mongodb.serverStatus.globalLock.currentQueue.readers");
    static constexpr MetricName kGlobalLockCurrentQueueWriters =
        MetricNameMaker::make("mongodb.serverStatus.globalLock.currentQueue.writers");
    static constexpr MetricName kGlobalLockActiveClientsTotal =
        MetricNameMaker::make("mongodb.serverStatus.globalLock.activeClients.total");
    static constexpr MetricName kGlobalLockActiveClientsReaders =
        MetricNameMaker::make("mongodb.serverStatus.globalLock.activeClients.readers");
    static constexpr MetricName kGlobalLockActiveClientsWriters =
        MetricNameMaker::make("mongodb.serverStatus.globalLock.activeClients.writers");

    static constexpr MetricName kOperationLatency =
        MetricNameMaker::make("mongodb.serverStatus.opLatencies.latency");

    // Op Counters
    static constexpr MetricName kInsertOpCount =
        MetricNameMaker::make("mongodb.serverStatus.opcounters.insert");
    static constexpr MetricName kQueryOpCount =
        MetricNameMaker::make("mongodb.serverStatus.opcounters.query");
    static constexpr MetricName kUpdateOpCount =
        MetricNameMaker::make("mongodb.serverStatus.opcounters.update");
    static constexpr MetricName kDeleteOpCount =
        MetricNameMaker::make("mongodb.serverStatus.opcounters.delete");
    static constexpr MetricName kGetMoreOpCount =
        MetricNameMaker::make("mongodb.serverStatus.opcounters.getmore");
    static constexpr MetricName kCommandOpCount =
        MetricNameMaker::make("mongodb.serverStatus.opcounters.command");
    // New in SERVER-123987 - Counts every top-level 'aggregate' command.
    static constexpr MetricName kAggregateOpCount =
        MetricNameMaker::make("mongodb.serverStatus.opcounters.aggregate");

    // Asserts - Counts every assertion failure broken down by `kind` attribute (one
    // of: "regular", "msg", "user", "tripwire"). Mirrors the per-type counters under
    // `serverStatus.asserts.*`; `warning` is omitted because nothing increments it, and
    // `rollovers` is omitted because the OTel counter is int64 and never wraps.
    // TODO (follow-up SERVER ticket): add a `command` attribute so failures can be sliced by
    // command name (the "(c)" approach from the design discussion).
    static constexpr MetricName kAsserts = MetricNameMaker::make("mongodb.serverStatus.asserts");

    // Query Performance Counters
    static constexpr MetricName kQueryExecutorScanned =
        MetricNameMaker::make("mongodb.serverStatus.metrics.queryExecutor.scanned");
    static constexpr MetricName kQueryExecutorScannedObjects =
        MetricNameMaker::make("mongodb.serverStatus.metrics.queryExecutor.scannedObjects");
    static constexpr MetricName kDocumentReturned =
        MetricNameMaker::make("mongodb.serverStatus.metrics.document.returned");

    // Memory tracking — system-wide high-water mark of the largest amount of memory (in bytes) ever
    // tracked for a single operation since process startup. Mirrors the serverStatus value at
    // metrics.query.peakMemoryUsageOperation.
    static constexpr MetricName kQueryPeakMemoryUsageOperation =
        MetricNameMaker::make("serverStatus.metrics.query.peakMemoryUsageOperation");

    // Memory tracking — current configured value of the
    // internalQueryMaxMemoryUsageBytesPerOperation server parameter, i.e. the operation-wide cap
    // (in bytes) on memory-tracked query stages. Mirrors the serverStatus value at
    // metrics.query.configuredMaxMemoryUsageBytesPerOperation.
    static constexpr MetricName kQueryConfiguredMaxMemoryUsageBytesPerOperation =
        MetricNameMaker::make(
            "serverStatus.metrics.query.configuredMaxMemoryUsageBytesPerOperation");

    // Memory tracking — number of times a query operation was failed (via an ExceededMemoryLimit
    // error) because it exceeded a memory-tracking limit. Mirrors the serverStatus value at
    // metrics.query.operationsFailedDueToMemoryLimit.
    static constexpr MetricName kQueryOperationsFailedDueToMemoryLimit =
        MetricNameMaker::make("serverStatus.metrics.query.operationsFailedDueToMemoryLimit");

    // Plan cache counters — classic engine
    static constexpr MetricName kPlanCacheClassicHits =
        MetricNameMaker::make("mongodb.serverStatus.metrics.query.planCache.classic.hits");
    static constexpr MetricName kPlanCacheClassicMisses =
        MetricNameMaker::make("mongodb.serverStatus.metrics.query.planCache.classic.misses");
    static constexpr MetricName kPlanCacheClassicSkipped =
        MetricNameMaker::make("mongodb.serverStatus.metrics.query.planCache.classic.skipped");
    static constexpr MetricName kPlanCacheClassicReplanned =
        MetricNameMaker::make("mongodb.serverStatus.metrics.query.planCache.classic.replanned");
    static constexpr MetricName kPlanCacheClassicReplannedPlanIsCachedPlan = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.query.planCache.classic.replanned_plan_is_cached_plan");
    static constexpr MetricName kPlanCacheClassicCachedPlansEvicted = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.query.planCache.classic.cached_plans_evicted");
    static constexpr MetricName kPlanCacheClassicInactiveCachedPlansReplaced =
        MetricNameMaker::make(
            "mongodb.serverStatus.metrics.query.planCache.classic.inactive_cached_plans_replaced");

    // Plan cache counters — SBE engine
    static constexpr MetricName kPlanCacheSbeHits =
        MetricNameMaker::make("mongodb.serverStatus.metrics.query.planCache.sbe.hits");
    static constexpr MetricName kPlanCacheSbeMisses =
        MetricNameMaker::make("mongodb.serverStatus.metrics.query.planCache.sbe.misses");
    static constexpr MetricName kPlanCacheSbeSkipped =
        MetricNameMaker::make("mongodb.serverStatus.metrics.query.planCache.sbe.skipped");
    static constexpr MetricName kPlanCacheSbeReplanned =
        MetricNameMaker::make("mongodb.serverStatus.metrics.query.planCache.sbe.replanned");
    static constexpr MetricName kPlanCacheSbeReplannedPlanIsCachedPlan = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.query.planCache.sbe.replanned_plan_is_cached_plan");
    static constexpr MetricName kPlanCacheSbeCachedPlansEvicted = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.query.planCache.sbe.cached_plans_evicted");
    static constexpr MetricName kPlanCacheSbeInactiveCachedPlansReplaced = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.query.planCache.sbe.inactive_cached_plans_replaced");

    // Query framework engine-mix counters
    static constexpr MetricName kQueryFrameworkFindSbe =
        MetricNameMaker::make("mongodb.serverStatus.metrics.query.queryFramework.find.sbe");
    static constexpr MetricName kQueryFrameworkFindClassic =
        MetricNameMaker::make("mongodb.serverStatus.metrics.query.queryFramework.find.classic");
    static constexpr MetricName kQueryFrameworkAggregateSbeOnly = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.query.queryFramework.aggregate.sbeOnly");
    static constexpr MetricName kQueryFrameworkAggregateClassicOnly = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.query.queryFramework.aggregate.classicOnly");
    static constexpr MetricName kQueryFrameworkAggregateSbeHybrid = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.query.queryFramework.aggregate.sbeHybrid");
    static constexpr MetricName kQueryFrameworkAggregateClassicHybrid = MetricNameMaker::make(
        "mongodb.serverStatus.metrics.query.queryFramework.aggregate.classicHybrid");

    // Fast-path planning counters
    static constexpr MetricName kFastPathIdHack =
        MetricNameMaker::make("mongodb.serverStatus.metrics.query.planning.fastPath.idHack");
    static constexpr MetricName kFastPathExpress =
        MetricNameMaker::make("mongodb.serverStatus.metrics.query.planning.fastPath.express");

    // Test-only
    static constexpr MetricName kTest1 = MetricNameMaker::make("test_only.metric1");
    static constexpr MetricName kTest2 = MetricNameMaker::make("test_only.metric2");
    static constexpr MetricName kTest3 = MetricNameMaker::make("test_only.metric3");
    static constexpr MetricName kTest4 = MetricNameMaker::make("test_only.metric4");
    static constexpr MetricName kTest5 = MetricNameMaker::make("test_only.metric5");
    static constexpr MetricName kTest6 = MetricNameMaker::make("test_only.metric6");
    static constexpr MetricName kTestShardMergeNone =
        MetricNameMaker::make("test_only.shard_merge_none");
    static constexpr MetricName kTestShardMergeShard =
        MetricNameMaker::make("test_only.shard_merge_shard");
    static constexpr MetricName kTestShardMergeRouter =
        MetricNameMaker::make("test_only.shard_merge_router");
    static constexpr MetricName kTestRouterMergeNone =
        MetricNameMaker::make("test_only.router_merge_none");
    static constexpr MetricName kTestRouterMergeShard =
        MetricNameMaker::make("test_only.router_merge_shard");
    static constexpr MetricName kTestRouterMergeRouter =
        MetricNameMaker::make("test_only.router_merge_router");
    // camelCase is not allowed.
    static constexpr MetricName kTestInvalid = MetricNameMaker::make("test_only.Metric");
};

}  // namespace otel::metrics
}  // namespace mongo
