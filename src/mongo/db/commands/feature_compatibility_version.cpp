// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0


#include "mongo/db/commands/feature_compatibility_version.h"

#include "mongo/base/error_codes.h"
#include "mongo/base/initializer.h"
#include "mongo/base/status.h"
#include "mongo/base/status_with.h"
#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/commands/feature_compatibility_version_gen.h"
#include "mongo/db/database_name.h"
#include "mongo/db/dbdirectclient.h"
#include "mongo/db/feature_compatibility_version_document_gen.h"
#include "mongo/db/feature_compatibility_version_documentation.h"
#include "mongo/db/feature_compatibility_version_parser.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/repl/optime.h"
#include "mongo/db/repl/replication_consistency_markers.h"
#include "mongo/db/repl/replication_coordinator.h"
#include "mongo/db/repl/replication_process.h"
#include "mongo/db/repl/storage_interface.h"
#include "mongo/db/server_options.h"
#include "mongo/db/server_parameter.h"
#include "mongo/db/service_context.h"
#include "mongo/db/shard_role/lock_manager/exception_util.h"
#include "mongo/db/shard_role/lock_manager/lock_manager_defs.h"
#include "mongo/db/shard_role/shard_catalog/catalog_raii.h"
#include "mongo/db/shard_role/shard_catalog/collection_catalog.h"
#include "mongo/db/shard_role/shard_catalog/collection_options.h"
#include "mongo/db/shard_role/transaction_resources.h"
#include "mongo/db/storage/storage_engine.h"
#include "mongo/db/storage/storage_options.h"
#include "mongo/db/topology/cluster_role.h"
#include "mongo/db/topology/vector_clock/vector_clock.h"
#include "mongo/db/version_context_feature_flags_gen.h"
#include "mongo/db/wire_version.h"
#include "mongo/db/write_concern_options.h"
#include "mongo/idl/idl_parser.h"
#include "mongo/logv2/log.h"
#include "mongo/stdx/unordered_map.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/str.h"
#include "mongo/util/uuid.h"
#include "mongo/util/version/releases.h"

#include <algorithm>
#include <initializer_list>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <boost/optional.hpp>
#include <fmt/format.h>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kCommand


namespace mongo {
using namespace std::literals::string_view_literals;

using repl::UnreplicatedWritesBlock;
using GenericFCV = multiversion::GenericFCV;
using FCV = multiversion::FeatureCompatibilityVersion;

namespace {

/**
 * TODO (SERVER-114661): Remove this workaround.
 *
 * On mongos, the FCV server parameter should not be defined. This is a workaround for the incorrect
 * Bazel linking of mongod_fcv to mongos.
 */
MONGO_INITIALIZER_GENERAL(DisableFCVParameterOnMongos,
                          ("EndServerParameterRegistration"),
                          ("default"))
(InitializerContext*) {
    if (!serverGlobalParams.clusterRole.hasExclusively(ClusterRole::RouterServer)) {
        return;
    }

    auto& parameterMap = ServerParameterSet::getNodeParameterSet()->getMap();
    if (auto it = parameterMap.find("featureCompatibilityVersion"); it != parameterMap.end()) {
        it->second->disable(true);
    }
}

/**
 * Utility class for recording permitted transitions between feature compatibility versions and
 * their on-disk representation as FeatureCompatibilityVersionDocument objects.
 */
class FCVTransitions {
public:
    FCVTransitions() {
        auto makeFCVDoc = [](
                              // What features we support during the transition.
                              FCV effectiveVersion,
                              // The transition's goal FCV.
                              boost::optional<FCV> targetVersion = boost::none,
                              // The previous FCV while downgrading.
                              boost::optional<FCV> previousVersion = boost::none) {
            FeatureCompatibilityVersionDocument fcvDoc;
            fcvDoc.setVersion(effectiveVersion);
            fcvDoc.setTargetVersion(targetVersion);
            fcvDoc.setPreviousVersion(previousVersion);
            return fcvDoc;
        };

        // Steady states - they have FCV documents but no _transitions entries.
        for (auto fcv :
             std::vector{GenericFCV::kLastLTS, GenericFCV::kLastContinuous, GenericFCV::kLatest}) {
            _fcvDocuments[fcv] = makeFCVDoc(fcv);
        }

        for (auto [from, upgrading, to] :
             std::vector{std::make_tuple(GenericFCV::kLastLTS,
                                         GenericFCV::kUpgradingFromLastLTSToLatest,
                                         GenericFCV::kLatest),
                         std::make_tuple(GenericFCV::kLastContinuous,
                                         GenericFCV::kUpgradingFromLastContinuousToLatest,
                                         GenericFCV::kLatest)}) {
            // Upgrade to latest. If this release's lastContinuous ==
            // lastLTS then the second loop iteration just overwrites the first.
            _transitions[{from, to}] = {upgrading};
            _fcvDocuments[upgrading] = makeFCVDoc(/*effective=*/from, /*target=*/to);
        }

        if (GenericFCV::kLastLTS != GenericFCV::kLastContinuous) {
            // Only config servers may request an upgrade from lastLTS to lastContinuous.
            _transitions[{GenericFCV::kLastLTS, GenericFCV::kLastContinuous}] = {
                .transitionalVersion = GenericFCV::kUpgradingFromLastLTSToLastContinuous,
                .onlyFromConfigServer = true};
            _fcvDocuments[GenericFCV::kUpgradingFromLastLTSToLastContinuous] = makeFCVDoc(
                /*effective=*/GenericFCV::kLastLTS, /*target=*/GenericFCV::kLastContinuous);
        }

        for (auto [downgrading, upgrading, to] :
             std::vector{std::make_tuple(GenericFCV::kDowngradingFromLatestToLastContinuous,
                                         GenericFCV::kUpgradingFromLastContinuousToLatest,
                                         GenericFCV::kLastContinuous),
                         std::make_tuple(GenericFCV::kDowngradingFromLatestToLastLTS,
                                         GenericFCV::kUpgradingFromLastLTSToLatest,
                                         GenericFCV::kLastLTS)}) {
            // Downgrade from latest.  If this release's lastContinuous ==
            // lastLTS then the second loop iteration just overwrites the first.
            _transitions[{GenericFCV::kLatest, to}] = {downgrading};
            _fcvDocuments[downgrading] =
                makeFCVDoc(/*effective=*/to, /*target=*/to, /*previous=*/GenericFCV::kLatest);
        }
    }

    /**
     * Given a server in FCV "actualVersion" and an upgrade/downgrade request to "requestedVersion",
     * returns either the corresponding transitional FCV, or none if the transition can not be done.
     * Some transitions can only be done if the request is from a config server.
     */
    boost::optional<ResolvedFCVTransition> resolveTransition(
        ServiceContext* serviceContext,
        const FeatureCompatibilityVersionDocument& fcvDoc,
        FCV requestedVersion,
        bool isFromConfigServer) const {
        auto origin = _computeRequestedTransitionOrigin(fcvDoc, requestedVersion);
        if (!origin.has_value()) {
            return boost::none;
        }

        const auto& [originalVersion, startPhase, isNewTransition] = *origin;
        invariant(!ServerGlobalParams::FCVSnapshot::isUpgradingOrDowngrading(originalVersion));

        // Check if the requested transition is supported.
        auto it = _transitions.find({originalVersion, requestedVersion});
        if (it == _transitions.end() || (it->second.onlyFromConfigServer && !isFromConfigServer)) {
            return boost::none;
        }

        // On sharded clusters, the config server generates a timestamp when it starts an upgrade
        // or downgrade, which is included in requests to other shards for replay protection.
        boost::optional<Timestamp> changeTimestamp;
        if (serverGlobalParams.clusterRole.has(ClusterRole::ConfigServer)) {
            auto now = VectorClock::get(serviceContext)->getTime();
            changeTimestamp =
                isNewTransition ? now.clusterTime().asTimestamp() : fcvDoc.getChangeTimestamp();
        }

        return ResolvedFCVTransition{it->second.transitionalVersion,
                                     startPhase,
                                     gFeatureFlagSymmetricFCV.isEnabled()
                                         ? SetFCVPhaseEnum::kCommitAddedFeatures
                                         : SetFCVPhaseEnum::kComplete,
                                     changeTimestamp};
    }

    /**
     * Get the document representation of a (perhaps transitional) version.
     */
    FeatureCompatibilityVersionDocument getFCVDocument(FCV currentVersion) const {
        auto it = _fcvDocuments.find(currentVersion);
        fassert(5147402, it != _fcvDocuments.end());
        return it->second;
    }

private:
    // Result of identifying which transition the caller is requesting and from which phase it
    // should start. Populated by _computeRequestedTransitionOrigin.
    struct RequestedTransitionOrigin {
        FCV originalVersion;
        SetFCVPhaseEnum startPhase;
        bool isNewTransition;
    };

    /**
     * Determine the direction and starting phase of the requested setFCV transition by reading the
     * on-disk FCV document. Three cases:
     *
     *   1. Doc records an in-progress phase (Symmetric FCV mid-transition): derive from/to from
     *      the doc fields and either resume from the recorded phase, return-to-origin, or reject.
     *   2. Doc has no phase and parses to a steady-state FCV: start a brand-new transition from
     *      kStart.
     *   3. Doc has no phase but parses to a transitional FCV (non-Symmetric FCV mid-transition):
     *      legacy behavior — always restart from kStart.
     *
     * Returns boost::none for impossible transitions (e.g. an "upgrading to downgrading" request
     * without the gFeatureFlagUpgradingToDowngrading flag enabled).
     */
    boost::optional<RequestedTransitionOrigin> _computeRequestedTransitionOrigin(
        const FeatureCompatibilityVersionDocument& fcvDoc, FCV requestedVersion) const {
        // Case 1: in-progress phase recorded in the doc (Symmetric FCV).
        if (fcvDoc.getPhase().has_value()) {
            // Phase is only ever written under Symmetric FCV (see
            // updateFeatureCompatibilityVersionDocument). Seeing it here with the flag disabled
            // means the on-disk state is inconsistent — refuse to act on it.
            tassert(ErrorCodes::IllegalOperation,
                    "FCV document has 'phase' field but Symmetric FCV is disabled",
                    gFeatureFlagSymmetricFCV.isEnabled());

            tassert(ErrorCodes::IllegalOperation,
                    "FCV document has 'phase' field but targetVersion is missing",
                    fcvDoc.getTargetVersion().has_value());

            // After kEnableTargetFeatures the in-memory FCV is already the target (per the parser
            // change), so we cannot use the in-memory FCV enum to determine protocol state — derive
            // from/to directly from the doc fields.
            //
            // Direction-agnostic field reading:
            //   - targetVersion is the destination FCV, set on every in-progress transition.
            //   - previousVersion, when present, is the source FCV.
            // The value_or fallback below makes this code correct for both schemas without
            // depending on `previousVersion.has_value()` as a direction signal.
            const FCV to = *fcvDoc.getTargetVersion();
            const FCV from = fcvDoc.getPreviousVersion().value_or(fcvDoc.getVersion());

            if (to == requestedVersion) {
                // Resuming the in-progress transition.
                return RequestedTransitionOrigin{
                    .originalVersion = from,
                    .startPhase = fcvDoc.getPhase().value(),
                    .isNewTransition = false,
                };
            }

            if (from == requestedVersion) {
                // Returning back to the original FCV ("upgrading to downgrading" / "downgrading
                // to upgrading"). Require the feature flag for returning from an in-progress
                // upgrade (from < to means it was an upgrade).
                if (!repl::feature_flags::gFeatureFlagUpgradingToDowngrading.isEnabled() &&
                    from < to) {
                    return boost::none;
                }
                return RequestedTransitionOrigin{
                    .originalVersion = to,
                    .startPhase = SetFCVPhaseEnum::kStart,
                    .isNewTransition = true,
                };
            }

            // Impossible transition (requested FCV is neither the destination nor the origin).
            return boost::none;
        }

        // No in-progress phase in the doc: either a steady-state (Case 2) or a non-Symmetric FCV
        // transitional state (Case 3) — phase is never written under non-Symmetric FCV.
        FCV actualVersion =
            uassertStatusOK(FeatureCompatibilityVersionParser::parse(fcvDoc.toBSON()));

        if (!ServerGlobalParams::FCVSnapshot::isUpgradingOrDowngrading(actualVersion)) {
            // Case 2: starting a new upgrade/downgrade from steady-state.
            return RequestedTransitionOrigin{.originalVersion = actualVersion,
                                             .startPhase = SetFCVPhaseEnum::kStart,
                                             .isNewTransition = true};
        }

        // Case 3: non-Symmetric FCV with a transitional FCV in the doc but no phase field.
        // Legacy behavior — always restart from kStart with a new change timestamp.
        // TODO (SERVER-127882): Once gFeatureFlagSymmetricFCV is permanently enabled
        // (when 9.0 becomes lastLTS), this entire Case 3 block becomes dead code — under
        // Symmetric, a transitional doc always carries the phase field and is handled by Case 1.
        auto transitionInfo = getTransitionFCVInfo(actualVersion);
        if (transitionInfo.to == requestedVersion) {
            return RequestedTransitionOrigin{.originalVersion = transitionInfo.from,
                                             .startPhase = SetFCVPhaseEnum::kStart,
                                             .isNewTransition = true};
        }

        if (transitionInfo.from == requestedVersion) {
            // Returning back to the original FCV after a failed upgrade/downgrade.
            if (!repl::feature_flags::gFeatureFlagUpgradingToDowngrading.isEnabled() &&
                requestedVersion < actualVersion) {
                return boost::none;
            }
            return RequestedTransitionOrigin{
                .originalVersion = transitionInfo.to,
                .startPhase = SetFCVPhaseEnum::kStart,
                .isNewTransition = true,
            };
        }

        // Impossible transition.
        return boost::none;
    }

    stdx::unordered_map<FCV, FeatureCompatibilityVersionDocument> _fcvDocuments;

    // Map: (fromVersion, newVersion) -> (transitional version, only from config server).
    struct TransitionInfo {
        FCV transitionalVersion;
        bool onlyFromConfigServer = false;
    };
    stdx::unordered_map<std::tuple<FCV, FCV>, TransitionInfo> _transitions;
} fcvTransitions;

/**
 * Taken in shared mode by any operations that need to ensure that the FCV does not change during
 * its execution.
 *
 * setFCV takes this lock in exclusive mode when changing the FCV value.
 */
ResourceMutex fcvDocumentLock("featureCompatibilityVersionDocumentLock");
// lastFCVUpdateTimestamp contains the latest oplog entry timestamp which updated the FCV.
// It is reset on rollback.
Timestamp lastFCVUpdateTimestamp;
std::mutex lastFCVUpdateTimestampMutex;

/**
 * Build update command for featureCompatibilityVersion document updates.
 */
void runUpdateCommand(OperationContext* opCtx, const FeatureCompatibilityVersionDocument& fcvDoc) {
    DBDirectClient client(opCtx);
    NamespaceString nss(NamespaceString::kServerConfigurationNamespace);

    BSONObjBuilder updateCmd;
    updateCmd.append("update", nss.coll());
    {
        BSONArrayBuilder updates(updateCmd.subarrayStart("updates"));
        {
            BSONObjBuilder updateSpec(updates.subobjStart());
            {
                BSONObjBuilder queryFilter(updateSpec.subobjStart("q"));
                queryFilter.append("_id", multiversion::kParameterName);
            }
            {
                BSONObjBuilder updateMods(updateSpec.subobjStart("u"));
                fcvDoc.serialize(&updateMods);
            }
            updateSpec.appendBool("upsert", true);
        }
    }
    auto timeout = opCtx->getWriteConcern().isImplicitDefaultWriteConcern()
        ? WriteConcernOptions::kNoTimeout
        : opCtx->getWriteConcern().wTimeout;
    auto newWC = WriteConcernOptions(
        WriteConcernOptions::kMajority, WriteConcernOptions::SyncMode::UNSET, timeout);
    updateCmd.append(WriteConcernOptions::kWriteConcernField, newWC.toBSON());

    // Update the featureCompatibilityVersion document stored in the server configuration
    // collection.
    BSONObj updateResult;
    client.runCommand(nss.dbName(), updateCmd.obj(), updateResult);
    uassertStatusOK(getStatusFromWriteCommandReply(updateResult));
}

}  // namespace

StatusWith<BSONObj> FeatureCompatibilityVersion::findFeatureCompatibilityVersionDocument(
    OperationContext* opCtx) try {
    // Storage reads can throw WriteConflictException, so retry the FCV document lookup.
    return writeConflictRetry(opCtx,
                              "findFeatureCompatibilityVersionDocument",
                              NamespaceString::kServerConfigurationNamespace,
                              [&] {
                                  // FCV is initialized before catalog repair on startup (as index
                                  // builds may care about FCV), which means that if we crash during
                                  // initial sync there may be incomplete foreground index builds
                                  // that stop us from loading the index catalog. As a result, we
                                  // need to perform a collection scan instead of findById(). The
                                  // collection also contains sharding configuration so there can
                                  // be more than one document, but it should still be a very small
                                  // number.
                                  auto result = repl::StorageInterface::get(opCtx)->findDocuments(
                                      opCtx,
                                      NamespaceString::kServerConfigurationNamespace,
                                      boost::none,
                                      repl::StorageInterface::ScanDirection::kForward,
                                      {},
                                      BoundInclusion::kIncludeStartKeyOnly,
                                      std::numeric_limits<size_t>::max());
                                  uassertStatusOK(result.getStatus());

                                  for (auto&& doc : result.getValue()) {
                                      if (doc["_id"].valueStringDataSafe() ==
                                          multiversion::kParameterName) {
                                          return doc;
                                      }
                                  }
                                  uasserted(ErrorCodes::NoSuchKey, "FCV document not found");
                              });
} catch (const DBException& ex) {
    return ex.toStatus();
}

ResolvedFCVTransition FeatureCompatibilityVersion::validateSetFeatureCompatibilityVersionRequest(
    OperationContext* opCtx, const SetFeatureCompatibilityVersion& setFCVRequest, FCV fromVersion) {

    auto newVersion = setFCVRequest.getCommandParameter();
    auto isFromConfigServer = setFCVRequest.getFromConfigServer().value_or(false);

    auto fcvObj = findFeatureCompatibilityVersionDocument(opCtx);
    if (!fcvObj.isOK()) {
        Status status = fcvObj.getStatus();
        tassert(12446900,
                str::stream() << "unexpected error while finding FCV document: " << status,
                ErrorCodes::isRetriableError(status) || ErrorCodes::isInterruption(status));
        uassertStatusOK(status.withContext(
            "failed to validate setFCV request because the existing FCV document "
            "could not be retrieved. Retry the setFCV request."));
    }

    auto fcvDoc = FeatureCompatibilityVersionDocument::parse(fcvObj.getValue());

    auto resolvedTransition = fcvTransitions.resolveTransition(
        opCtx->getServiceContext(), fcvDoc, newVersion, isFromConfigServer);
    uassert(5147403,
            fmt::format("cannot set featureCompatibilityVersion to '{}' while "
                        "featureCompatibilityVersion is '{}'",
                        multiversion::toString(newVersion),
                        multiversion::toString(fromVersion)),
            resolvedTransition.has_value());

    auto isCleaningServerMetadata = fcvDoc.getIsCleaningServerMetadata();

    if (isCleaningServerMetadata.is_initialized() && *isCleaningServerMetadata) {

        bool downgradeInProgress =
            fcvDoc.getTargetVersion() < fcvDoc.getPreviousVersion().value_or(fcvDoc.getVersion());

        auto transitionInfo = getTransitionFCVInfo(resolvedTransition->transitionalVersion);
        bool downgradeRequired = transitionInfo.to < transitionInfo.from;

        uassert(10778001,
                "Cannot downgrade featureCompatibilityVersion if a previous FCV upgrade "
                "stopped in the middle of cleaning up internal server metadata. Retry the FCV "
                "upgrade until it succeeds before attempting to downgrade the FCV.",
                !downgradeRequired || downgradeInProgress);
        uassert(7428200,
                "Cannot upgrade featureCompatibilityVersion if a previous FCV downgrade stopped in "
                "the middle of cleaning up internal server metadata. Retry the FCV downgrade until "
                "it succeeds before attempting to upgrade the FCV.",
                downgradeRequired || !downgradeInProgress);
    }


    bool hasOngoingLiveRestore =
        opCtx->getServiceContext()->getStorageEngine()->hasOngoingLiveRestore();
    uassert(9901800,
            "Cannot change featureCompatibilityVersion while the storage engine is performing a "
            "live-restore. Retry when the restore process finishes.",
            !hasOngoingLiveRestore);

    auto setFCVPhase = setFCVRequest.getPhase();
    if (!isFromConfigServer || !setFCVPhase) {
        return *resolvedTransition;
    }

    auto changeTimestamp = setFCVRequest.getChangeTimestamp();
    uassert(5563500,
            "The 'changeTimestamp' field is missing even though the node is running as a "
            "shard. This may indicate that the 'setFeatureCompatibilityVersion' command "
            "was invoked directly against the shard.",
            changeTimestamp);
    auto previousTimestamp = fcvDoc.getChangeTimestamp();

    if (setFCVPhase == SetFCVPhaseEnum::kStart) {
        uassert(
            5563501,
            "Shard received a timestamp for phase 1 of the 'setFeatureCompatibilityVersion' "
            "command which is too old, so the request is discarded. This may indicate that the "
            "request is related to a previous invocation of the 'setFeatureCompatibilityVersion' "
            "command which, for example, was temporarily stuck on network.",
            !previousTimestamp || previousTimestamp <= changeTimestamp);
    } else {
        // Under Symmetric FCV, after kEnableTargetFeatures the in-memory FCV is already the
        // target while the protocol is still in progress. Accept both the legacy transitional
        // state and the case where the doc records an in-progress phase.
        uassert(5563601,
                "Cannot transition to fully upgraded or fully downgraded state if the shard is not "
                "in kUpgrading or kDowngrading state",
                serverGlobalParams.featureCompatibility.acquireFCVSnapshot()
                        .isUpgradingOrDowngrading() ||
                    fcvDoc.getPhase().has_value());

        tassert(5563502,
                "Shard received a request for phase 2 of the 'setFeatureCompatibilityVersion' "
                "command that cannot be correlated with the previous one, so the request is "
                "discarded. This may indicate that the request for step 1 was not received or "
                "processed properly.",
                previousTimestamp);

        uassert(5563503,
                "Shard received a timestamp for phase 2 of the 'setFeatureCompatibilityVersion' "
                "command that does not match the one received for phase 1, so the request is "
                "discarded. This could indicate, for example, that the request is related to a "
                "previous invocation of the 'setFeatureCompatibilityVersion' command which, for "
                "example, was temporarily stuck on network.",
                previousTimestamp == changeTimestamp);
    }

    uassert(11947900,
            "Shard received a request to run a phase of the 'setFeatureCompatibilityVersion' "
            "command that was already done, so the request is discarded. This could indicate, "
            "for example, that the request is related to a previous invocation of the "
            "'setFeatureCompatibilityVersion' command which, for example, was temporarily stuck "
            "on network.",
            changeTimestamp > previousTimestamp || *setFCVPhase >= resolvedTransition->startPhase);

    // Sharded cluster FCV protocol: Only run the specified phase.
    resolvedTransition->startPhase = *setFCVPhase;
    resolvedTransition->endPhase = *setFCVPhase;
    resolvedTransition->changeTimestamp = changeTimestamp;

    return *resolvedTransition;
}

void FeatureCompatibilityVersion::updateFeatureCompatibilityVersionDocument(
    OperationContext* opCtx,
    FCV version,
    boost::optional<SetFCVPhaseEnum> phase,
    boost::optional<Timestamp> changeTimestamp,
    boost::optional<bool> setIsCleaningServerMetadata,
    unique_function<void()> withFCVLockHeld) {

    invariant(!shard_role_details::getLocker(opCtx)->isLocked());
    Lock::ExclusiveLock fcvChangeRegion(opCtx, fcvDocumentLock);

    if (withFCVLockHeld) {
        withFCVLockHeld();
    }

    // We may have just stepped down, in which case we should not proceed.
    opCtx->checkForInterrupt();

    // Create the new FCV document that we want to replace the FCV document to.
    FeatureCompatibilityVersionDocument newFCVDoc = fcvTransitions.getFCVDocument(version);

    newFCVDoc.setChangeTimestamp(changeTimestamp);
    newFCVDoc.setPhase(gFeatureFlagSymmetricFCV.isEnabled() ? phase : boost::none);

    tassert(11948400,
            "Transition beyond kComplete phase requires the symmetric FCV feature flag to be "
            "enabled, but it is not",
            !phase.has_value() || phase <= SetFCVPhaseEnum::kComplete ||
                gFeatureFlagSymmetricFCV.isEnabled());

    if (phase.has_value() && phase > SetFCVPhaseEnum::kComplete &&
        ServerGlobalParams::FCVSnapshot::isUpgradingOrDowngrading(version)) {
        auto transitionInfo = getTransitionFCVInfo(version);
        newFCVDoc.setVersion(transitionInfo.to);
        newFCVDoc.setTargetVersion(transitionInfo.to);
        newFCVDoc.setPreviousVersion(transitionInfo.from);
    }

    // The setIsCleaningServerMetadata parameter can either be true, false, or boost::none.
    // True indicates we want to set the isCleaningServerMetadata FCV document field to true.
    // False indicates we want to remove the isCleaningServerMetadata FCV document field.
    // boost::none indicates that we don't want to change the current value of the
    // isCleaningServerMetadata field.
    if (setIsCleaningServerMetadata.is_initialized()) {
        // True case: set isCleaningServerMetadata doc field to true.
        if (*setIsCleaningServerMetadata) {
            newFCVDoc.setIsCleaningServerMetadata(true);
        }
        // Else, false case: don't set the isCleaningServerMetadata field in newFCVDoc. This is
        // because runUpdateCommand overrides the current whole FCV document with what is in
        // newFCVDoc so not setting the field is effectively removing it.
    } else {
        // boost::none case:
        // If we don't want to update the isCleaningServerMetadata, we need to make sure not to
        // override the existing field if it exists, so get the current isCleaningServerMetadata
        // field value from the current FCV document and set it in newFCVDoc.
        // This is to protect against the case where a previous FCV transition failed
        // in the isCleaningServerMetadata phase, and the user runs setFCV again. In that
        // case we do not want to remove the existing isCleaningServerMetadata FCV doc field
        // because it would not be safe to upgrade the FCV.
        auto currentFCVObj = findFeatureCompatibilityVersionDocument(opCtx);
        if (!currentFCVObj.isOK()) {
            Status status = currentFCVObj.getStatus();
            tassert(12446901,
                    str::stream() << "unexpected error while finding FCV document: " << status,
                    ErrorCodes::isRetriableError(status) || ErrorCodes::isInterruption(status));
            uassertStatusOK(status.withContext(
                "failed to update FCV document because the existing FCV document "
                "could not be retrieved. Retry the setFCV request."));
        }

        auto currentFCVDoc = FeatureCompatibilityVersionDocument::parse(currentFCVObj.getValue());

        auto currentIsCleaningServerMetadata = currentFCVDoc.getIsCleaningServerMetadata();
        if (currentIsCleaningServerMetadata.is_initialized() && *currentIsCleaningServerMetadata) {
            newFCVDoc.setIsCleaningServerMetadata(*currentIsCleaningServerMetadata);
        }
    }

    // Replace the current FCV document with newFCVDoc.
    runUpdateCommand(opCtx, newFCVDoc);
}

Timestamp FeatureCompatibilityVersion::setIfCleanStartup(
    OperationContext* opCtx,
    repl::StorageInterface* storageInterface,
    const multiversion::FeatureCompatibilityVersion& minimumRequiredFCV,
    long long term) {
    if (!hasNoReplicatedCollections(opCtx)) {
        if (!gDefaultStartupFCV.get().empty()) {
            LOGV2(7557701,
                  "Ignoring the provided defaultStartupFCV parameter since the FCV already exists");
        }
        return {};
    }
    return setStartupFCVDocument(opCtx, storageInterface, minimumRequiredFCV, term);
}

Timestamp FeatureCompatibilityVersion::setStartupFCVDocument(
    OperationContext* opCtx,
    repl::StorageInterface* storageInterface,
    const multiversion::FeatureCompatibilityVersion& minimumRequiredFCV,
    long long term,
    bool createCollection) {
    auto defaultStartupFCVSnapshot = gDefaultStartupFCV.get();

    // If an FCV was specified at startup through a startup parameter, set it to that FCV.
    // Otherwise, set it to an FCV implicitly selected as per the node's configuration.
    FeatureCompatibilityVersionDocument fcvDoc;
    if (defaultStartupFCVSnapshot.empty()) {
        // The config server will run setFeatureCompatibilityVersion as part of addShard, but some
        // new features can block downgrade and require manual intervention. To mitigate this, if
        // the server was started as a shard, the default featureCompatibilityVersion is the minimum
        // required FCV. This minimizes the chance of requiring a manual intervention.
        const auto implicitStartupFCV = [&minimumRequiredFCV]() {
            const bool preferDowngradeFCV = serverGlobalParams.clusterRole.isShardOnly();
            if (preferDowngradeFCV) {
                return minimumRequiredFCV > GenericFCV::kLastLTS ? minimumRequiredFCV
                                                                 : GenericFCV::kLastLTS;
            } else {
                return GenericFCV::kLatest;
            }
        }();
        fcvDoc.setVersion(implicitStartupFCV);
    } else {
        std::string_view versionString = std::string_view(defaultStartupFCVSnapshot);
        FCV parsedVersion;

        if (versionString == multiversion::toString(GenericFCV::kLastLTS)) {
            parsedVersion = GenericFCV::kLastLTS;
        } else if (versionString == multiversion::toString(GenericFCV::kLastContinuous)) {
            parsedVersion = GenericFCV::kLastContinuous;
        } else if (versionString == multiversion::toString(GenericFCV::kLatest)) {
            parsedVersion = GenericFCV::kLatest;
        } else {
            parsedVersion = GenericFCV::kLatest;
            LOGV2_WARNING_OPTIONS(7557700,
                                  {logv2::LogTag::kStartupWarnings},
                                  "The provided 'defaultStartupFCV' is not a valid FCV. Setting "
                                  "the FCV to the latest FCV instead",
                                  "defaultStartupFCV"_attr = versionString,
                                  "latestFCV"_attr = multiversion::toString(GenericFCV::kLatest));
        }

        if (parsedVersion < minimumRequiredFCV) {
            LOGV2_WARNING_OPTIONS(11392800,
                                  {logv2::LogTag::kStartupWarnings},
                                  "The provided 'defaultStartupFCV' is lower than the minimum "
                                  "required FCV for this deployment. Setting the FCV to the "
                                  "minimum required FCV instead",
                                  "defaultStartupFCV"_attr = multiversion::toString(parsedVersion),
                                  "minimumRequiredFCV"_attr =
                                      multiversion::toString(minimumRequiredFCV));
            parsedVersion = minimumRequiredFCV;
        }

        fcvDoc.setVersion(parsedVersion);
    }

    auto action = [&]() {
        Timestamp timestamp;
        NamespaceString nss(NamespaceString::kServerConfigurationNamespace);
        if (createCollection) {
            CollectionOptions options;
            options.uuid = UUID::gen();
            uassertStatusOK(storageInterface->createCollection(opCtx, nss, options));
        }

        writeConflictRetry(opCtx, "setFCVOnCleanStartup", nss, [&] {
            WriteUnitOfWork wuow(opCtx);

            // Register a callback to update the timestamp on committing the FCV document.
            if (term != repl::OpTime::kUninitializedTerm) {
                shard_role_details::getRecoveryUnit(opCtx)->onCommit(
                    [&timestamp](OperationContext*, boost::optional<Timestamp> commitTime) {
                        if (commitTime) {
                            timestamp = *commitTime;
                        }
                    });
            }

            // We then insert the featureCompatibilityVersion document into the server configuration
            // collection. The server parameter will be updated on commit by the op observer.
            // Leave the timestamp empty to be populated by the OpObserver.
            uassertStatusOK(storageInterface->insertDocument(
                opCtx, nss, repl::TimestampedBSONObj{fcvDoc.toBSON(), Timestamp()}, term));
            wuow.commit();
        });
        return timestamp;
    };

    if (term == repl::OpTime::kUninitializedTerm) {
        // If the persistence layer supports untimestamped writes, it can choose to not provide a
        // term. Doing so will skip writing to the oplog, but FCV will still be propagated via
        // initial sync.
        UnreplicatedWritesBlock unreplicatedWritesBlock(opCtx);
        return action();
    } else {
        return action();
    }
}

bool FeatureCompatibilityVersion::hasNoReplicatedCollections(OperationContext* opCtx) {
    std::vector<DatabaseName> dbNames = catalog::listDatabases();
    auto catalog = CollectionCatalog::get(opCtx);
    for (auto&& dbName : dbNames) {
        Lock::DBLock dbLock(opCtx, dbName, MODE_S);
        for (auto&& collNss : catalog->getAllCollectionNamesFromDb(opCtx, dbName)) {
            if (collNss.isReplicated()) {
                return false;
            }
        }
    }
    return true;
}

void FeatureCompatibilityVersion::updateMinWireVersion(OperationContext* opCtx) {
    WireSpec& wireSpec = WireSpec::getWireSpec(opCtx->getServiceContext());
    const auto fcvSnapshot = serverGlobalParams.featureCompatibility.acquireFCVSnapshot();
    const auto currentFcv = fcvSnapshot.getVersion();
    // The reason we set the minWireVersion to LATEST_WIRE_VERSION when downgrading from latest as
    // well as on upgrading to latest is because we shouldn’t decrease the minWireVersion until we
    // have fully downgraded to the lower FCV in case we get any backwards compatibility breakages,
    // since during `kDowngradingFrom_X_to_Y` we may still be stopping/cleaning up any features from
    // the upgraded FCV. In essence, a node with the upgraded FCV/binary should not be able to
    // communicate with downgraded binary nodes until the FCV is completely downgraded to
    // `kVersion_Y`.
    if (currentFcv == GenericFCV::kLatest ||
        (fcvSnapshot.isUpgradingOrDowngrading() &&
         currentFcv != GenericFCV::kUpgradingFromLastLTSToLastContinuous)) {
        // FCV == kLatest or FCV is upgrading/downgrading to or from kLatest.
        WireSpec::Specification newSpec = *wireSpec.get();
        newSpec.incomingInternalClient.minWireVersion = LATEST_WIRE_VERSION;
        newSpec.outgoing.minWireVersion = LATEST_WIRE_VERSION;
        wireSpec.reset(std::move(newSpec));
    } else if (currentFcv == GenericFCV::kUpgradingFromLastLTSToLastContinuous ||
               currentFcv == GenericFCV::kLastContinuous) {
        // FCV == kLastContinuous or upgrading to kLastContinuous.
        WireSpec::Specification newSpec = *wireSpec.get();
        newSpec.incomingInternalClient.minWireVersion = LAST_CONT_WIRE_VERSION;
        newSpec.outgoing.minWireVersion = LAST_CONT_WIRE_VERSION;
        wireSpec.reset(std::move(newSpec));
    } else {
        invariant(currentFcv == GenericFCV::kLastLTS);
        WireSpec::Specification newSpec = *wireSpec.get();
        newSpec.incomingInternalClient.minWireVersion = LAST_LTS_WIRE_VERSION;
        newSpec.outgoing.minWireVersion = LAST_LTS_WIRE_VERSION;
        wireSpec.reset(std::move(newSpec));
    }
}

void FeatureCompatibilityVersion::initializeForStartup(OperationContext* opCtx) {
    // Global write lock must be held.
    invariant(shard_role_details::getLocker(opCtx)->isW());
    auto featureCompatibilityVersion = findFeatureCompatibilityVersionDocument(opCtx);
    if (!featureCompatibilityVersion.isOK()) {
        const auto& status = featureCompatibilityVersion.getStatus();
        // NamespaceNotFound is expected on a new cluster, and NoSuchKey is expected if the
        // featureCompatibilityVersion document is not found and --repair is used.
        if (status != ErrorCodes::NamespaceNotFound && status != ErrorCodes::NoSuchKey) {
            LOGV2_FATAL(11379202, "FCV initialization failed", "status"_attr = status);
        }
        serverGlobalParams.featureCompatibility.acquireFCVSnapshot().logFCVWithContext("startup"sv);
        return;
    }

    // If the server configuration collection already contains a valid
    // featureCompatibilityVersion document, cache it in-memory as a server parameter.
    auto swVersion =
        FeatureCompatibilityVersionParser::parse(featureCompatibilityVersion.getValue());

    // Note this error path captures all cases of an FCV document existing, but with any
    // unacceptable value. This includes unexpected cases with no path forward such as the FCV
    // value not being a string.
    if (!swVersion.isOK()) {
        uassertStatusOK({ErrorCodes::MustDowngrade,
                         str::stream()
                             << "UPGRADE PROBLEM: Found an invalid featureCompatibilityVersion "
                                "document (ERROR: "
                             << swVersion.getStatus()
                             << "). If the current featureCompatibilityVersion is below "
                             << multiversion::toString(multiversion::GenericFCV::kLastLTS)
                             << ", see the documentation on upgrading at "
                             << feature_compatibility_version_documentation::upgradeLink() << "."});
    }

    auto version = swVersion.getValue();
    auto onDiskFCVDoc =
        FeatureCompatibilityVersionDocument::parse(featureCompatibilityVersion.getValue());
    serverGlobalParams.mutableFCV.setVersionFromFCVDocument(onDiskFCVDoc);
    FeatureCompatibilityVersion::updateMinWireVersion(opCtx);
    const auto fcvSnapshot = serverGlobalParams.featureCompatibility.acquireFCVSnapshot();
    fcvSnapshot.logFCVWithContext("startup"sv);

    // A target version means that the last setFCV command did not complete, so we print a warning.
    if (onDiskFCVDoc.getTargetVersion()) {
        LOGV2_WARNING_OPTIONS(
            4978301,
            {logv2::LogTag::kStartupWarnings},
            "A featureCompatibilityVersion upgrade/downgrade did not complete. To fix this, "
            "use "
            "the setFeatureCompatibilityVersion command to resume the upgrade/downgrade",
            "currentfeatureCompatibilityVersion"_attr = multiversion::toString(version));
    }
}

// Fatally asserts if the featureCompatibilityVersion document is not initialized, when
// required.
void FeatureCompatibilityVersion::fassertInitializedAfterStartup(OperationContext* opCtx) {
    Lock::GlobalWrite lk(opCtx);
    const auto replProcess = repl::ReplicationProcess::get(opCtx);
    const bool usingReplication =
        repl::ReplicationCoordinator::get(opCtx)->getSettings().isReplSet();

    // The node did not complete the last initial sync. If the initial sync flag is set and we
    // are part of a replica set, we expect the version to be initialized as part of initial
    // sync after startup.
    bool needInitialSync = usingReplication && replProcess &&
        replProcess->getConsistencyMarkers()->getInitialSyncFlag(opCtx);
    if (needInitialSync) {
        return;
    }

    auto fcvDocument = findFeatureCompatibilityVersionDocument(opCtx);

    auto dbNames = catalog::listDatabases();
    bool nonLocalDatabases = std::any_of(
        dbNames.begin(), dbNames.end(), [](auto dbName) { return dbName != DatabaseName::kLocal; });

    // Fail to start up if there is no featureCompatibilityVersion document and there are
    // non-local databases present.
    if (!fcvDocument.isOK() && nonLocalDatabases) {
        LOGV2_FATAL_NOTRACE(40652,
                            "Unable to start up mongod due to missing featureCompatibilityVersion "
                            "document. Please run with --repair to restore the document.",
                            "status"_attr = fcvDocument.getStatus());
    }

    // If we are part of a replica set and are started up with no data files, we do not set the
    // featureCompatibilityVersion until a primary is chosen. For this case, we expect the
    // in-memory featureCompatibilityVersion parameter to still be uninitialized until after
    // startup. In standalone mode, FCV is initialized during startup, even in read-only mode.
    bool isWriteableStorageEngine = storageGlobalParams.engine != "devnull";
    if (isWriteableStorageEngine && (!usingReplication || nonLocalDatabases)) {
        invariant(
            serverGlobalParams.featureCompatibility.acquireFCVSnapshot().isVersionInitialized());
    }
}

void FeatureCompatibilityVersion::afterStartupActions(OperationContext* opCtx) {
    fassertInitializedAfterStartup(opCtx);
}

void FeatureCompatibilityVersion::advanceLastFCVUpdateTimestamp(Timestamp fcvUpdateTimestamp) {
    std::lock_guard lk(lastFCVUpdateTimestampMutex);
    if (fcvUpdateTimestamp > lastFCVUpdateTimestamp) {
        lastFCVUpdateTimestamp = fcvUpdateTimestamp;
    }
}

void FeatureCompatibilityVersion::clearLastFCVUpdateTimestamp() {
    std::lock_guard lk(lastFCVUpdateTimestampMutex);
    lastFCVUpdateTimestamp = Timestamp();
}


void FeatureCompatibilityVersionParameter::append(OperationContext* opCtx,
                                                  BSONObjBuilder* b,
                                                  std::string_view name) {
    const auto fcvSnapshot = serverGlobalParams.featureCompatibility.acquireFCVSnapshot();
    uassert(ErrorCodes::UnknownFeatureCompatibilityVersion,
            str::stream() << name << " is not yet known.",
            fcvSnapshot.isVersionInitialized());

    // Report version/targetVersion/previousVersion from the on-disk document, falling back to the
    // in-memory one when only it is present (e.g. during initial sync).
    FeatureCompatibilityVersionDocument fcvDoc;
    auto onDiskFcvObj = FeatureCompatibilityVersion::findFeatureCompatibilityVersionDocument(opCtx);
    if (onDiskFcvObj.isOK()) {
        auto onDiskFcvDoc = FeatureCompatibilityVersionDocument::parse(onDiskFcvObj.getValue());
        fcvDoc.setVersion(onDiskFcvDoc.getVersion());
        fcvDoc.setTargetVersion(onDiskFcvDoc.getTargetVersion());
        fcvDoc.setPreviousVersion(onDiskFcvDoc.getPreviousVersion());
    } else {
        fcvDoc = fcvTransitions.getFCVDocument(fcvSnapshot.getVersion());
    }
    BSONObjBuilder featureCompatibilityVersionBuilder(b->subobjStart(name));
    featureCompatibilityVersionBuilder.appendElements(fcvDoc.toBSON().removeField("_id"));

    if (!fcvDoc.getTargetVersion()) {
        // If the FCV has been recently set to the fully upgraded FCV but is not part of the
        // majority snapshot, then if we do a binary upgrade, we may see the old FCV at startup.
        // It is not safe to do oplog application on the new binary at that point.  So we make
        // sure that when we report the FCV, it is in the majority snapshot. (The same
        // consideration applies at downgrade, where if a recently-set fully downgraded FCV is
        // not part of the majority snapshot, the downgraded binary will see the upgrade FCV and
        // fail.)
        const auto replCoordinator = repl::ReplicationCoordinator::get(opCtx);
        const bool isReplSet = replCoordinator && replCoordinator->getSettings().isReplSet();
        auto neededMajorityTimestamp = [] {
            std::lock_guard lk(lastFCVUpdateTimestampMutex);
            return lastFCVUpdateTimestamp;
        }();
        if (isReplSet && !neededMajorityTimestamp.isNull()) {
            auto status = replCoordinator->awaitTimestampCommitted(opCtx, neededMajorityTimestamp);
            // If majority reads are not supported, we will take a full snapshot on clean
            // shutdown and the new FCV will be included, so upgrade is possible.
            if (status.code() != ErrorCodes::CommandNotSupported)
                uassertStatusOK(
                    status.withContext("Most recent 'featureCompatibilityVersion' was not in the "
                                       "majority snapshot on this node"));
        }
    }
}

Status FeatureCompatibilityVersionParameter::setFromString(std::string_view) {
    return {ErrorCodes::IllegalOperation,
            str::stream() << name() << " cannot be set via setParameter. See "
                          << feature_compatibility_version_documentation::compatibilityLink()
                          << "."};
}

bool isFcvTransitionInProgress(OperationContext* opCtx) {
    tassert(
        13172000,
        "Expected the FCV region to be held before checking whether an FCV transition is in "
        "progress",
        shard_role_details::getLocker(opCtx)->isLockHeldForMode(fcvDocumentLock.getRid(), MODE_IS));
    bool transitionInProgress = false;
    serverGlobalParams.featureCompatibility.withAcquiredFCVDocument([&](const auto* fcvDoc) {
        tassert(13138000, "Expected the FCV document to be present", fcvDoc);
        transitionInProgress = fcvDoc->getPhase().has_value();
    });
    return transitionInProgress;
}

FixedFCVRegion::FixedFCVRegion(OperationContext* opCtx)
    : _lk([&] {
          invariant(!shard_role_details::getLocker(opCtx)->isLocked());
          invariant(!shard_role_details::getLocker(opCtx)->isRSTLLocked());
          return Lock::SharedLock(opCtx, fcvDocumentLock);
      }()) {}

FixedFCVRegion::~FixedFCVRegion() = default;

// Note that the FixedFCVRegion only prevents the on-disk FCV from changing, not
// the in-memory FCV. (which for example could be reset during initial sync). The operator* and
// operator-> functions return a MutableFCV, which could change at different points in time. If you
// wanted to get a consistent snapshot of the in-memory FCV, you should still use the
// ServerGlobalParams::MutableFCV's acquireFCVSnapshot() function to get a FCVSnapshot.
const ServerGlobalParams::MutableFCV& FixedFCVRegion::operator*() const {
    return serverGlobalParams.featureCompatibility;
}

const ServerGlobalParams::MutableFCV* FixedFCVRegion::operator->() const {
    return &serverGlobalParams.featureCompatibility;
}

bool FixedFCVRegion::operator==(const FCV& other) const {
    return serverGlobalParams.featureCompatibility.acquireFCVSnapshot().getVersion() == other;
}

bool FixedFCVRegion::operator!=(const FCV& other) const {
    return !(*this == other);
}

}  // namespace mongo
